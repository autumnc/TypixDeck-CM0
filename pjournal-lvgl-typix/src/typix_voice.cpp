#include "typix_voice.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <utility>

using typix_frame::Frame;
using typix_frame::bool_text;
using typix_frame::encode;
using typix_frame::make_frame;
using typix_frame::text_to_bool;

namespace typix_voice_ipc {

namespace {

int64_t mono_ms() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

}  // namespace

// ── 通道 ────────────────────────────────────────────────────────────────────

VoiceChannel::~VoiceChannel() { close(); }

VoiceChannel::VoiceChannel(VoiceChannel &&o) noexcept { *this = std::move(o); }

VoiceChannel &VoiceChannel::operator=(VoiceChannel &&o) noexcept {
    if(this == &o) return *this;
    close();
    _fd = o._fd;
    _in = std::move(o._in);
    _error = std::move(o._error);
    _timed_out = o._timed_out;
    o._fd = -1;
    return *this;
}

void VoiceChannel::adopt(int fd) {
    close();
    _fd = fd;
}

void VoiceChannel::close() {
    if(_fd >= 0) ::close(_fd);
    _fd = -1;
    _in.clear();
}

bool VoiceChannel::fail(const std::string &why) {
    _error = why;
    close();
    return false;
}

std::string VoiceChannel::default_path() {
    const char *e = getenv("TYPIX_VOICE_SOCK");
    if(e && *e) return e;
    const char *home = getenv("HOME");
    if(!home || !*home) return std::string();
    return std::string(home) + "/.typix-voice/sock";
}

bool VoiceChannel::connect() {
    close();
    std::string path = default_path();
    if(path.empty()) {
        _error = "no socket path (HOME unset?)";
        return false;
    }
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if(fd < 0) {
        _error = std::string("socket: ") + strerror(errno);
        return false;
    }
    ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    if(path.size() + 1 > sizeof(sockaddr_un::sun_path)) {
        ::close(fd);
        _error = "socket path too long: " + path;
        return false;
    }
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    if(::connect(fd, (sockaddr *)&addr, sizeof(addr)) < 0) {
        _error = "connect " + path + ": " + strerror(errno);
        ::close(fd);
        return false;
    }
    _fd = fd;
    _error.clear();
    return true;
}

bool VoiceChannel::send(const Frame &f) {
    if(_fd < 0) return fail("not connected");
    std::string buf = encode(f);
    size_t off = 0;
    while(off < buf.size()) {
        ssize_t n = ::send(_fd, buf.data() + off, buf.size() - off, MSG_NOSIGNAL);
        if(n > 0) {
            off += (size_t)n;
            continue;
        }
        if(n == 0) return fail("peer closed");
        if(errno == EINTR || errno == EAGAIN) continue;
        if(errno == EPIPE) return fail("peer closed");
        return fail(std::string("send: ") + strerror(errno));
    }
    return true;
}

bool VoiceChannel::recv(Frame &f, int timeout_ms) {
    _timed_out = false;
    const int64_t deadline = timeout_ms < 0 ? INT64_MAX : mono_ms() + (int64_t)timeout_ms;
    for(;;) {
        long used = typix_frame::decode_frame(_in.data(), _in.size(), f);
        if(used > 0) {
            _in.erase(0, (size_t)used);
            return true;
        }
        if(used < 0) return fail("protocol error");
        if(_fd < 0) return fail("not connected");
        // 对端一直喂解不出完整帧的字节:解到一半就重来的那些残渣不该无限攒着。
        if(_in.size() > typix_frame::kMaxFrameBytes + 65536) return fail("input buffer overflow");

        int wait = -1;
        if(deadline != INT64_MAX) {
            int64_t left = deadline - mono_ms();
            wait = left < 0 ? 0 : (int)std::min<int64_t>(left, INT32_MAX);
        }
        pollfd p{};
        p.fd = _fd;
        p.events = POLLIN;
        int pr = ::poll(&p, 1, wait);
        if(pr == 0) {
            _timed_out = true;
            return false;
        }
        if(pr < 0) {
            if(errno == EINTR) continue;
            return fail(std::string("poll: ") + strerror(errno));
        }
        char buf[4096];
        ssize_t n = ::read(_fd, buf, sizeof buf);
        if(n == 0) return fail("peer closed");
        if(n < 0) {
            if(errno == EINTR || errno == EAGAIN) continue;
            return fail(std::string("read: ") + strerror(errno));
        }
        _in.append(buf, (size_t)n);
    }
}

}  // namespace typix_voice_ipc

// ── app 侧状态镜像 ──────────────────────────────────────────────────────────

namespace {

using typix_voice_ipc::kOpBye;
using typix_voice_ipc::kOpError;
using typix_voice_ipc::kOpStart;
using typix_voice_ipc::kOpStatus;
using typix_voice_ipc::kOpStop;
using typix_voice_ipc::kOpText;
using typix_voice_ipc::VoiceChannel;

VoiceChannel g_chan;
bool g_active = false;
bool g_recording = false;
std::string g_status;
std::string g_text;
std::string g_error;

// 把 daemon 发来的帧收干(非阻塞)。没有帧了就返回,不阻塞调用方 —— 它多半正在
// LVGL 的 tick 里。
void pump() {
    if(!g_chan.connected()) {
        // 连接已经没了(降级过,或者半路断的):占用状态不能留着,不然状态栏会一直挂着
        // 「录音中」。g_error 不动 —— 那是要拿给用户看的一句话,归 degrade() 写;断线
        // 本身是静默的,和以前那套「识别中…然后什么都没有了」的观感一致。
        g_active = false;
        g_recording = false;
        return;
    }
    for(;;) {
        Frame f;
        if(!g_chan.recv(f, 0)) break;
        if(f.op == kOpStatus) {
            g_active = f.fields.size() > 0 && text_to_bool(f.fields[0]);
            g_recording = f.fields.size() > 1 && text_to_bool(f.fields[1]);
            g_status = f.fields.size() > 2 ? f.fields[2] : std::string();
        } else if(f.op == kOpText && !f.fields.empty()) {
            g_text = f.fields[0];
            g_active = false;
            g_recording = false;
        } else if(f.op == kOpError && !f.fields.empty()) {
            g_error = f.fields[0];
            g_active = false;
            g_recording = false;
        }
        // 认不出的 op 就丢掉:以后 daemon 加新 op 时,老 app 不该因此断连。
    }
    // recv 返回 false 既可能是「只是没帧了」,也可能是连接断了(通道已经把
    // fd 判死)。后者要把会话收掉,不然状态栏会一直挂着「识别中…」。
    if(!g_chan.connected()) {
        g_active = false;
        g_recording = false;
    }
}

// daemon 连不上或者半路断了,都走这里:一句话告诉用户为什么没反应,然后当成没有听写。
void degrade(const std::string &why) {
    g_active = false;
    g_recording = false;
    g_chan.close();
    g_error = why;
}

}  // namespace

void voice_begin() {
    pump();
    if(g_active) return;
    g_text.clear();
    g_error.clear();
    if(!g_chan.connected() && !g_chan.connect()) {
        degrade("听写服务未运行");
        return;
    }
    if(!g_chan.send(make_frame(kOpStart))) {
        degrade("听写服务未运行");
        return;
    }
    // 先乐观地立起来:状态栏要靠它显示「● 录音中」,而 daemon 的确认帧要下一趟
    // tick 才收得到。
    g_active = true;
    g_recording = true;
    g_status.clear();
}

void voice_end() {
    if(!g_chan.connected()) return;
    if(g_active && !g_recording) return;  // 已经在识别了,别重复发
    g_chan.send(make_frame(kOpStop));
    g_recording = false;
}

bool voice_active() {
    pump();
    return g_active;
}

std::string voice_status_text() {
    pump();
    if(!g_status.empty()) return g_status;
    return g_recording ? "● 录音中" : "识别中…";
}

bool voice_pop_text(std::string &out) {
    pump();
    if(g_text.empty()) return false;
    out = std::move(g_text);
    g_text.clear();
    return true;
}

bool voice_pop_error(std::string &out) {
    pump();
    if(g_error.empty()) return false;
    out = std::move(g_error);
    g_error.clear();
    return true;
}
