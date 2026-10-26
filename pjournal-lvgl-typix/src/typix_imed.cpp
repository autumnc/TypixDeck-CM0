// typix-imed:常驻的输入法服务。
//
// 全机器只有这一个进程连 fcitx5 —— glib / GDBus 的那一整套静态闭包只背在这一份里。
// 每个要打字的 app 开一条 unix socket 连过来,这边为每条连接建一个引擎实例(自己的
// InputContext、自己的信号订阅)。app 侧因此彻底不碰 glib,产物里那 2~3MB 就没了。
//
// 单线程 GMainLoop 跑到底:监听 socket、每个客户端 fd、每 100ms 一次的 pump 定时器,
// 全都挂在默认 GMainContext 上。引擎里那些同步 D-Bus 往返(一次 ProcessKeyEvent 最坏
// 3s)会把整条循环按住 —— 设备上同一时刻只有一个 app 在打字,这个取舍和原来「每个 app
// 各自压着 lv_lock 等」是同一回事,只是搬到了这里。
//
// 掉线/重连/方案切换这类「没人问、状态自己变了」的变化,由引擎的 change 回调攒成一位
// 旗标,pump 回来后统一推一帧 kOpPush。客户端那个 lv_timer 非阻塞收 —— 正好顶替原来
// app 内 pump() 的角色,所以 app 侧一行都不用改。
//
// 连不上 fcitx5(session bus 没起 / fcitx5 没跑 / 客户端没连)一律降级:各连接各自的
// 引擎 handle_key 返回 false,不崩。

#include "fcitx5_ime.h"
#include "typix_ime_channel.h"
#include "typix_ime_proto.h"

#include <gio/gio.h>
#include <glib-unix.h>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <memory>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

using namespace typix_ime_ipc;

namespace {

// svlogd -tt 自己会打时间戳,这里只出一行正文。
void ilog(const std::string &s) {
    std::fprintf(stdout, "%s\n", s.c_str());
    std::fflush(stdout);
}

struct Client {
    ImeChannel chan;
    std::string program = "app";
    Fcitx5Ime engine;
    guint src = 0;         // 这个 fd 的 GSource id;0 = 已经摘掉了
    bool needs_push = false;  // 引擎报过「状态变了」,等这一圈 pump 走完再推
    bool dead = false;
};

std::map<int, std::unique_ptr<Client>> g_clients;  // key = fd
GMainLoop *g_loop = nullptr;
int g_listen_fd = -1;
// drain() 会把默认 context 上排队的 source 全派发一遍,包括这个 100ms 的 tick 和各个
// 客户端 fd —— 也就是说 on_tick 可能在别的东西的调用栈里被重入。重入了就直接让路。
bool g_ticking = false;

ImeState snapshot(const Fcitx5Ime &e) {
    ImeState s;
    s.connected = e.connected();
    // 客户端镜像的是「用户意图」那一位(enabled);它自己的 active() 再与 connected()。
    // 这样客户端的 toggle()(set_active(!_state.active))和引擎里的翻转对得上。
    s.active = e.enabled();
    s.fullwidth = e.fullwidth();
    s.trad = e.trad();
    s.english = e.english();
    s.highlight = e.highlight_index();
    s.page = e.current_page();
    s.has_next = e.has_next();
    s.schema = e.schema_name();
    s.preedit = e.composition();
    s.candidates = e.all_candidates();
    return s;
}

// 标记这一条连接没了。真正的对象销毁推迟到 on_tick 的收尸那一步:这里可能正跑在某个
// engine 方法的调用栈里(glib 的 fd source 是在 drain() 里派发的),当场 erase 会把还在
// 栈上的引擎拆掉。
void kill_client(Client *c) {
    if(c->dead) return;
    c->dead = true;
    // 先摘 source 再关 fd:fd 号关了会被复用,留着 source 就会在别的 fd 上误触发。
    if(c->src) {
        g_source_remove(c->src);
        c->src = 0;
    }
    c->chan.close();
}

bool reply(Client &c, const ImeState &st) {
    if(!c.chan.send(state_frame(st, kOpState))) {
        kill_client(&c);
        return false;
    }
    return true;
}

void handle_request(Client &c, const Frame &f) {
    Fcitx5Ime &e = c.engine;
    switch(f.op) {
    case kOpHello:
        // 只是给日志留个名字,没有应答 —— 客户端发完就不管了。
        if(!f.fields.empty() && !f.fields[0].empty()) c.program = f.fields[0];
        ilog("client " + c.program + ": hello");
        return;
    case kOpBye:
        ilog("client " + c.program + ": bye");
        kill_client(&c);
        return;
    case kOpGetState:
        reply(c, snapshot(e));
        return;
    case kOpKey: {
        long key = text_to_long(f.fields.empty() ? std::string() : f.fields[0], -1);
        std::string out;
        bool consumed = e.handle_key((int)key, out);
        ImeState st = snapshot(e);
        st.consumed = consumed;
        st.commit = out;
        reply(c, st);
        return;
    }
    case kOpSetActive:
        e.set_active(text_to_bool(f.fields.empty() ? std::string() : f.fields[0]));
        break;
    case kOpToggle:
        e.toggle();
        break;
    case kOpToggleFullwidth:
        e.toggle_fullwidth();
        break;
    case kOpToggleTrad:
        e.toggle_trad();
        break;
    case kOpToggleEnglish:
        e.toggle_english();
        break;
    case kOpSwitchSchema: {
        bool switched = e.switch_schema();
        ImeState st = snapshot(e);
        st.consumed = switched;  // 切换成没成功和「这个键被吃了」共用这一位
        reply(c, st);
        return;
    }
    case kOpPageUp:
        e.prev_page();
        break;
    case kOpPageDown:
        e.next_page();
        break;
    default:
        // 未知 op(或者客户端把 daemon 方向的 op 发回来了)一律断连:协议错没有补救
        // 的价值,留着只会让后面每一帧都错位。
        ilog("client " + c.program + ": bad op, dropping");
        kill_client(&c);
        return;
    }
    reply(c, snapshot(e));
}

gboolean on_client_in(gint, GIOCondition cond, gpointer data) {
    auto *c = static_cast<Client *>(data);
    if(c->dead) return G_SOURCE_REMOVE;
    // 一次把缓冲里的帧全收干。0 超时 = 不等,拿到半帧就停下(_in 里留着,下次接着拼)。
    while(true) {
        Frame f;
        if(!c->chan.recv(f, 0)) break;
        handle_request(*c, f);
        if(c->dead) return G_SOURCE_REMOVE;
    }
    // recv 返回 false 有两种:只是这次没凑齐一帧(连接还好着),或者对端没了/协议错
    // (channel 已经把连接判死)。只有后者要收尸。
    if(!c->chan.connected()) {
        kill_client(c);
        return G_SOURCE_REMOVE;
    }
    if(cond & (G_IO_HUP | G_IO_ERR | G_IO_NVAL)) {
        kill_client(c);
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

gboolean on_accept(gint fd, GIOCondition cond, gpointer) {
    if(cond & (G_IO_ERR | G_IO_NVAL)) return G_SOURCE_CONTINUE;
    while(true) {
        int cfd = ::accept(fd, nullptr, nullptr);
        if(cfd < 0) {
            if(errno == EINTR) continue;
            if(errno == EAGAIN || errno == EWOULDBLOCK) break;
            ilog(std::string("accept: ") + strerror(errno));
            break;
        }
        ::fcntl(cfd, F_SETFD, FD_CLOEXEC);

        // 目录 0700 + socket 0600 已经把范围收在自己 uid 里了,这一道是双保险。
        struct ucred cred {};
        socklen_t clen = sizeof cred;
        if(getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) != 0 || cred.uid != getuid()) {
            ilog("refused connection from uid " + std::to_string((long)cred.uid));
            ::close(cfd);
            continue;
        }

        auto owned = std::make_unique<Client>();
        Client *c = owned.get();
        c->chan.adopt(cfd);
        // 回调里只记一位旗标:它是在 pump() 里被调的,那时候引擎还在栈上,不能推、更不能拆。
        c->engine.set_change_callback([c] { c->needs_push = true; });
        c->src = g_unix_fd_add(cfd, G_IO_IN, on_client_in, c);
        g_clients[cfd] = std::move(owned);
        ilog("client fd " + std::to_string(cfd) + ": accepted");
    }
    return G_SOURCE_CONTINUE;
}

// 每 100ms 一趟:驱动所有引擎(收信号、按退避重连),然后把攒下的变化推出去、给死掉的
// 连接收尸。推和收尸都放在所有 pump 退栈之后 —— 这样它们碰到任何对象时,栈上都没有
// 属于那个对象的方法。
gboolean on_tick(gpointer) {
    if(g_ticking) return G_SOURCE_CONTINUE;
    g_ticking = true;

    for(auto &kv : g_clients) {
        Client &c = *kv.second;
        if(c.dead) continue;
        c.engine.pump();
    }

    for(auto &kv : g_clients) {
        Client &c = *kv.second;
        if(c.dead || !c.needs_push) continue;
        c.needs_push = false;
        if(!c.chan.send(state_frame(snapshot(c.engine), kOpPush))) kill_client(&c);
    }

    for(auto it = g_clients.begin(); it != g_clients.end();) {
        if(it->second->dead) {
            ilog("client fd " + std::to_string(it->first) + ": closed");
            it = g_clients.erase(it);
        } else {
            ++it;
        }
    }

    g_ticking = false;
    return G_SOURCE_CONTINUE;
}

gboolean on_quit(gpointer) {
    if(g_loop) g_main_loop_quit(g_loop);
    return G_SOURCE_REMOVE;
}

bool setup_listener(std::string &path_out, std::string &err) {
    std::string path = ImeChannel::default_path();
    if(path.empty()) {
        err = "拿不到 socket 路径(HOME 没设?)";
        return false;
    }
    size_t slash = path.find_last_of('/');
    std::string dir = slash == std::string::npos ? std::string() : path.substr(0, slash);
    if(!dir.empty() && ::mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) {
        err = "mkdir " + dir + ": " + strerror(errno);
        return false;
    }

    // 已经有一个在跑的话让给它(runsv 可能会在我们还没退干净时又拉一个起来),
    // 抢着 bind 只会把前一个的客户端弄丢。
    {
        ImeChannel probe;
        if(probe.connect()) {
            err = "已经有一个 typix-imed 在 " + path + " 上听着了";
            return false;
        }
    }
    // 上一份进程留下的 socket 文件(bind 会 EADDRINUSE)。上面探过了,真活着就不会走到这。
    ::unlink(path.c_str());

    if(path.size() + 1 > sizeof(sockaddr_un::sun_path)) {
        err = "socket 路径太长: " + path;
        return false;
    }
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if(fd < 0) {
        err = std::string("socket: ") + strerror(errno);
        return false;
    }
    ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    ::fcntl(fd, F_SETFL, O_NONBLOCK);

    sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    if(::bind(fd, (sockaddr *)&addr, sizeof addr) != 0) {
        err = "bind " + path + ": " + strerror(errno);
        ::close(fd);
        return false;
    }
    ::chmod(path.c_str(), 0600);
    if(::listen(fd, 16) != 0) {
        err = std::string("listen: ") + strerror(errno);
        ::close(fd);
        return false;
    }
    g_listen_fd = fd;
    path_out = path;
    return true;
}

}  // namespace

int main() {
    // 客户端断了之后我们这边写回去会撞 EPIPE。不装 SIG_IGN 的话默认动作是杀进程。
    signal(SIGPIPE, SIG_IGN);

    std::string path, err;
    if(!setup_listener(path, err)) {
        ilog("启动失败: " + err);
        return 1;
    }
    ilog("typix-imed listening on " + path);

    g_unix_fd_add(g_listen_fd, G_IO_IN, on_accept, nullptr);
    g_timeout_add(100, on_tick, nullptr);
    g_unix_signal_add(SIGTERM, on_quit, nullptr);
    g_unix_signal_add(SIGINT, on_quit, nullptr);

    g_loop = g_main_loop_new(nullptr, FALSE);
    g_main_loop_run(g_loop);
    ilog("typix-imed 退出");

    // 收尾:引擎析构里会退订 D-Bus 信号。客户端那个 socket 文件留着,下次启动会先探活
    // 再 unlink+bind。
    g_clients.clear();
    if(g_listen_fd >= 0) ::close(g_listen_fd);
    return 0;
}
