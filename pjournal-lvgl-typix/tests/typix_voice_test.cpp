// typix-voice-agent 的听写线协议 + app 侧瘦客户端的单元测试。不碰 glib、不碰 LVGL、
// 不碰 ALSA,宿主机直接跑。
//
// 两层:
//   - VoiceChannel:拿 socketpair 起一对,一端是待测通道,另一端在一条线程里按脚本
//     收/发(和 typix_ime_test.cpp 同一手法)。
//   - app 侧那几个 voice_* 函数:全局状态镜像,只有一个实例,所以用例必须顺序跑;
//     假 daemon 在一个临时 unix socket 路径上听,`TYPIX_VOICE_SOCK` 指过去。
#include "typix_frame.h"
#include "typix_voice.h"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

using typix_frame::Frame;
using typix_frame::bool_text;
using typix_frame::encode;
using typix_frame::make_frame;
using typix_voice_ipc::kOpError;
using typix_voice_ipc::kOpStart;
using typix_voice_ipc::kOpStatus;
using typix_voice_ipc::kOpStop;
using typix_voice_ipc::kOpText;
using typix_voice_ipc::VoiceChannel;

static std::atomic<int> g_failed{0};
static std::atomic<int> g_checks{0};
static const char *g_case = "";

#define CHECK(cond)                                                          \
    do {                                                                     \
        g_checks.fetch_add(1);                                               \
        if(!(cond)) {                                                        \
            std::fprintf(stderr, "FAIL [%s] line %d: %s\n", g_case, __LINE__, \
                         #cond);                                             \
            g_failed.fetch_add(1);                                           \
        }                                                                    \
    } while(0)

namespace {

Frame status_frame(bool active, bool recording, const std::string &text) {
    return make_frame(kOpStatus, {bool_text(active), bool_text(recording), text});
}

// 轮询到 cond 成立,最多 ms 毫秒。听写的收帧是 tick 驱动的(非阻塞),所以「等它到」
// 只能靠这么转;真到了就立刻返回,不白等满。
bool wait_for(const std::function<bool()> &cond, int ms = 2000) {
    for(int i = 0; i < ms; ++i) {
        if(cond()) return true;
        usleep(1000);
    }
    return cond();
}

// ---------- 通道 ----------

struct Pair {
    VoiceChannel client;
    VoiceChannel peer;
    bool make() {
        int sv[2] = {-1, -1};
        if(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return false;
        client.adopt(sv[0]);
        peer.adopt(sv[1]);
        return true;
    }
};

void test_channel_roundtrip() {
    g_case = "channel roundtrip";
    Pair p;
    CHECK(p.make());
    std::thread daemon([&] {
        Frame f;
        if(!p.peer.recv(f, 2000)) return;
        CHECK(f.op == kOpStart && f.fields.empty());
        CHECK(p.peer.send(make_frame(kOpText, {"你好", "world"})));
    });
    CHECK(p.client.send(make_frame(kOpStart)));
    Frame resp;
    CHECK(p.client.recv(resp, 2000));
    daemon.join();
    CHECK(resp.op == kOpText);
    CHECK(resp.fields.size() == 2 && resp.fields[0] == "你好" && resp.fields[1] == "world");
}

void test_channel_split_writes() {
    g_case = "channel split writes";
    Pair p;
    CHECK(p.make());
    std::thread daemon([&] {
        Frame f;
        if(!p.peer.recv(f, 2000)) return;
        std::string wire = encode(make_frame(kOpText, {"分片到达"}));
        // 一个字节一个字节地写,中间留缝,逼客户端把碎片拼起来。
        for(char c : wire) {
            if(::send(p.peer.fd(), &c, 1, MSG_NOSIGNAL) != 1) return;
            usleep(300);
        }
    });
    CHECK(p.client.send(make_frame(kOpStart)));
    Frame resp;
    CHECK(p.client.recv(resp, 5000));
    daemon.join();
    CHECK(resp.op == kOpText && resp.fields.size() == 1 && resp.fields[0] == "分片到达");
}

void test_channel_unknown_op_passes_through() {
    g_case = "channel unknown op passes through";
    Pair p;
    CHECK(p.make());
    // 和 IME 那条不一样:VoiceChannel 不校验 op(以后 daemon 加新 op 时,老 app 不该
    // 因此断连),认不认是上面 pump() 的事。
    CHECK(p.peer.send(make_frame(0x55, {"x"})));
    Frame f;
    CHECK(p.client.recv(f, 1000));
    CHECK(f.op == 0x55 && f.fields.size() == 1 && f.fields[0] == "x");
    CHECK(p.client.connected());
}

void test_channel_timeout_keeps_connection() {
    g_case = "channel timeout keeps connection";
    Pair p;
    CHECK(p.make());
    Frame f;
    CHECK(!p.client.recv(f, 50));
    CHECK(p.client.timed_out());
    CHECK(p.client.connected());  // 只是这次没等到,连接还好着
    CHECK(p.peer.send(make_frame(kOpText, {"后来"})));
    CHECK(p.client.recv(f, 1000));
    CHECK(f.op == kOpText && f.fields[0] == "后来");
}

void test_channel_peer_close() {
    g_case = "channel peer close";
    Pair p;
    CHECK(p.make());
    p.peer.close();
    Frame f;
    CHECK(!p.client.recv(f, 1000));
    CHECK(!p.client.timed_out());
    CHECK(!p.client.connected());
    CHECK(!p.client.send(make_frame(kOpStop)));  // 已经 fence 掉了,发不出去
}

void test_channel_protocol_error_fences() {
    g_case = "channel protocol error fences";
    Pair p;
    CHECK(p.make());
    // 合法 op + 字段数 0xffffffff:解不出来,当协议错断开,而不是傻等更多字节。
    std::string bad;
    bad.push_back((char)kOpStart);
    bad.push_back((char)0xff);
    bad.push_back((char)0xff);
    bad.push_back((char)0xff);
    bad.push_back((char)0xff);
    CHECK(::send(p.peer.fd(), bad.data(), bad.size(), MSG_NOSIGNAL) == (ssize_t)bad.size());
    Frame f;
    CHECK(!p.client.recv(f, 1000));
    CHECK(!p.client.connected());
}

// ---------- 假 daemon(真 socket 路径)----------

std::string temp_sock_path(const std::string &tag) {
    return "/tmp/typix-voice-test-" + tag + "-" + std::to_string((long)::getpid()) + ".sock";
}

// 在一条临时 unix socket 上听,把 TYPIX_VOICE_SOCK 指过去。每接受一条连接就在这条
// 线程里跑一遍 script(方便脚本化:收一帧、发一帧)。
//
// 收连接用 poll + 200ms 超时转,而不是死等 accept —— 用例万一少连了一次,析构时能
// 靠 stop_ 干净退出,不会把整个测试挂住。
class FakeDaemon {
public:
    using Script = std::function<void(VoiceChannel &peer, int index)>;

    FakeDaemon(const std::string &tag, int conns, Script script)
        : path_(temp_sock_path(tag)), conns_(conns), script_(std::move(script)) {
        ::unlink(path_.c_str());
        lfd_ = ::socket(AF_UNIX, SOCK_STREAM, 0);
        CHECK(lfd_ >= 0);
        if(lfd_ < 0) return;
        ::fcntl(lfd_, F_SETFL, O_NONBLOCK);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::memcpy(addr.sun_path, path_.c_str(), path_.size() + 1);
        CHECK(::bind(lfd_, (sockaddr *)&addr, sizeof addr) == 0);
        CHECK(::listen(lfd_, 8) == 0);
        ::setenv("TYPIX_VOICE_SOCK", path_.c_str(), 1);
        th_ = std::thread([this] { run(); });
    }

    ~FakeDaemon() {
        stop_ = true;
        if(th_.joinable()) th_.join();
        if(lfd_ >= 0) ::close(lfd_);
        ::unlink(path_.c_str());
    }

    const std::string &path() const { return path_; }

private:
    void run() {
        for(int i = 0; i < conns_ && !stop_.load(); ++i) {
            pollfd p{};
            p.fd = lfd_;
            p.events = POLLIN;
            const int pr = ::poll(&p, 1, 200);
            if(pr <= 0) {
                --i;
                continue;
            }
            const int cfd = ::accept(lfd_, nullptr, nullptr);
            if(cfd < 0) {
                if(errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                    --i;
                    continue;
                }
                break;
            }
            VoiceChannel peer(cfd);
            script_(peer, i);
        }
    }

    std::string path_;
    int conns_;
    Script script_;
    int lfd_ = -1;
    std::thread th_;
    std::atomic<bool> stop_{false};
};

// ---------- app 侧全局状态 ----------

void test_client_absent_daemon() {
    g_case = "client absent daemon";
    // 这个必须排在任何 FakeDaemon 之前:全局通道是单实例,连着的时候不会再连一遍。
    // 指到一个没人听的路径上,应当当场降级,而不是卡住或者崩。
    ::setenv("TYPIX_VOICE_SOCK", temp_sock_path("nobody").c_str(), 1);

    voice_begin();
    CHECK(!voice_active());
    std::string err;
    CHECK(voice_pop_error(err));
    CHECK(err == "听写服务未运行");
    // 降级之后一切照旧:再按一次还是同样一句话,不崩。
    voice_begin();
    CHECK(voice_pop_error(err) && err == "听写服务未运行");
    voice_end();  // 没连着,应当是空操作
    CHECK(!voice_pop_text(err));
}

void test_client_roundtrip() {
    g_case = "client roundtrip";
    FakeDaemon fake("roundtrip", 1, [](VoiceChannel &peer, int) {
        Frame f;
        if(!peer.recv(f, 2000)) return;
        CHECK(f.op == kOpStart);
        if(!peer.send(status_frame(true, true, "● 录音中"))) return;
        if(!peer.recv(f, 2000)) return;
        CHECK(f.op == kOpStop);
        if(!peer.send(status_frame(true, false, "识别中…"))) return;
        CHECK(peer.send(make_frame(kOpText, {"你好世界"})));
    });

    voice_begin();
    CHECK(voice_active());  // 乐观立起来:确认帧要下一趟 tick 才收得到
    std::string st;
    CHECK(wait_for([&] { return (st = voice_status_text()) == "● 录音中"; }));
    voice_end();
    std::string got;
    CHECK(wait_for([&] { return voice_pop_text(got); }));
    CHECK(got == "你好世界");
    CHECK(!voice_active());  // 结果到手,占用结束
}

void test_client_error_surfaces() {
    g_case = "client error surfaces";
    FakeDaemon fake("error", 1, [](VoiceChannel &peer, int) {
        Frame f;
        if(!peer.recv(f, 2000)) return;
        CHECK(f.op == kOpStart);
        CHECK(peer.send(make_frame(kOpError, {"麦克风忙"})));
    });

    voice_begin();
    std::string err;
    CHECK(wait_for([&] { return voice_pop_error(err); }));
    CHECK(err == "麦克风忙");
    CHECK(!voice_active());
}

void test_client_begin_twice_one_start() {
    g_case = "client begin twice one start";
    FakeDaemon fake("twice", 1, [](VoiceChannel &peer, int) {
        Frame f;
        if(!peer.recv(f, 2000)) return;
        CHECK(f.op == kOpStart);
        // 第二次 begin 不该再发一个 START —— 松手那一下才是紧接着的下一帧。
        if(!peer.recv(f, 2000)) return;
        CHECK(f.op == kOpStop);
        CHECK(peer.send(make_frame(kOpText, {"一"})));
    });

    voice_begin();
    voice_begin();
    voice_end();
    std::string got;
    CHECK(wait_for([&] { return voice_pop_text(got); }));
    CHECK(got == "一");
}

void test_client_daemon_dies() {
    g_case = "client daemon dies";
    // 两条连接:第一条说到一半消失,第二条验证客户端会自己重连。
    FakeDaemon fake("dies", 2, [](VoiceChannel &peer, int idx) {
        Frame f;
        if(!peer.recv(f, 2000)) return;
        CHECK(f.op == kOpStart);
        if(idx == 0) {
            CHECK(peer.send(status_frame(true, true, "● 录音中")));
            // 不给结果,直接消失。
        } else {
            CHECK(peer.send(make_frame(kOpText, {"重连"})));
        }
    });

    voice_begin();
    // 连接断在这轮会话中间:占用状态要收掉,不然状态栏一直挂着「录音中」。
    CHECK(wait_for([&] { return !voice_active(); }));
    // 这不是「服务未运行」那种显式降级,是连接自己断的 —— 不该冒出错误文案。
    std::string err;
    CHECK(!voice_pop_error(err));

    // 断了之后下一次长按要能重新连上(通道自毁过,voice_begin 会新建一条)。
    voice_begin();
    CHECK(voice_active());
    std::string got;
    CHECK(wait_for([&] { return voice_pop_text(got); }));
    CHECK(got == "重连");
}

}  // namespace

int main() {
    test_channel_roundtrip();
    test_channel_split_writes();
    test_channel_unknown_op_passes_through();
    test_channel_timeout_keeps_connection();
    test_channel_peer_close();
    test_channel_protocol_error_fences();

    test_client_absent_daemon();
    test_client_roundtrip();
    test_client_error_surfaces();
    test_client_begin_twice_one_start();
    test_client_daemon_dies();

    if(g_failed.load() != 0) {
        std::fprintf(stderr, "%d/%d checks failed\n", g_failed.load(), g_checks.load());
        return 1;
    }
    std::printf("typix-voice: %d checks passed\n", g_checks.load());
    return 0;
}
