#include "typix_ime_channel.h"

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

namespace typix_ime_ipc {

namespace {

int64_t mono_ms() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

}  // namespace

ImeChannel::~ImeChannel() { close(); }

ImeChannel::ImeChannel(ImeChannel &&o) noexcept { *this = std::move(o); }

ImeChannel &ImeChannel::operator=(ImeChannel &&o) noexcept {
    if(this == &o) return *this;
    close();
    _fd = o._fd;
    _in = std::move(o._in);
    _error = std::move(o._error);
    _timed_out = o._timed_out;
    o._fd = -1;
    return *this;
}

void ImeChannel::adopt(int fd) {
    close();
    _fd = fd;
}

void ImeChannel::close() {
    if(_fd >= 0) ::close(_fd);
    _fd = -1;
    _in.clear();
}

bool ImeChannel::fail(const std::string &why) {
    _error = why;
    close();
    return false;
}

std::string ImeChannel::default_path() {
    const char *e = getenv("TYPIX_IME_SOCK");
    if(e && *e) return e;
    const char *home = getenv("HOME");
    if(!home || !*home) return std::string();
    return std::string(home) + "/.typix-ime/sock";
}

bool ImeChannel::connect() {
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

bool ImeChannel::send(const Frame &f) {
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

bool ImeChannel::recv(Frame &f, int timeout_ms) {
    _timed_out = false;
    const int64_t deadline =
        timeout_ms < 0 ? INT64_MAX : mono_ms() + (int64_t)timeout_ms;
    for(;;) {
        long used = decode(_in.data(), _in.size(), f);
        if(used > 0) {
            _in.erase(0, (size_t)used);
            return true;
        }
        if(used < 0) return fail("protocol error");
        if(_fd < 0) return fail("not connected");
        // 对端一直喂解不出完整帧的字节:解到一半就重来的那些残渣不该无限攒着。
        if(_in.size() > kMaxFrameBytes + 65536) return fail("input buffer overflow");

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

bool ImeChannel::request(const Frame &req, uint8_t want, Frame &resp,
                         const std::function<void(const Frame &)> &on_push,
                         int timeout_ms) {
    if(!send(req)) return false;
    const int64_t deadline = mono_ms() + (int64_t)timeout_ms;
    for(;;) {
        int64_t left = deadline - mono_ms();
        if(left < 0) left = 0;
        Frame f;
        if(!recv(f, (int)left)) {
            // 放弃等这个应答了。对端随时可能把那条应答补上来,它会污染下一次请求
            // (被当成新请求的答复读走),所以超时即关掉连接、让上层重连。本机的 daemon
            // 正常是亚毫秒应答,走到这里说明它已经不对劲了。
            if(_timed_out) close();
            return false;
        }
        if(f.op == want) {
            resp = std::move(f);
            return true;
        }
        if(f.op == kOpPush) {
            if(on_push) on_push(f);
            continue;
        }
        // 这条路上不该出现别的 op。丢掉继续等,别把不是应答的东西当应答交出去。
    }
}

}  // namespace typix_ime_ipc
