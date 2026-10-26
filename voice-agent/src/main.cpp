#include "audio_pipe.h"
#include "dictation.h"
#include "edit_mode.h"
#include "foreground.h"
#include "keywatch.h"
#include "log.h"
#include "mcp.h"
#include "store.h"
#include "xiaozhi.h"

#include <atomic>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#ifndef TYPIX_KEYBOARD
#define TYPIX_KEYBOARD ""
#endif

namespace {

// 一次「按键长按」的触发。begin=true 是按下够久了、false 是松手。
// force=true 的那条是顶排 △ —— 它是个**全局**快捷键,不管前台是哪个 app 都归小智
// (启动器除外,那股 △ 长按是它自己的「重扫 app」);空格那条相反,只在启动器上空着
// 的时候才归小智(见 session_loop 里的分流表)。
struct Trigger {
    bool begin;
    bool force;
};

std::mutex g_mu;
std::condition_variable g_cv;
std::deque<Trigger> g_events;
std::atomic<bool> g_quit{false};

void on_signal(int) {
    g_quit = true;
    g_cv.notify_all();
}

void push_event(bool begin, bool force) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_events.push_back(Trigger {begin, force});
    }
    g_cv.notify_all();
}

// 松手事件到了吗?到了就吃掉。
bool take_release() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_events.empty() && !g_events.front().begin) {
        g_events.pop_front();
        return true;
    }
    return false;
}

// 一直录到松手,边录边把 16k 单声道喂给小智。返回 false 表示这一句别往下走了
// (麦克风读挂了,或者进程要退)。
bool record_and_feed() {
    // 听写那条连接(app 发来的 START)也在开这台声卡。路由上两者不会同时发生 ——
    // 两边都是「按住才录」,而叫小智按的是 △、听写按的是空格,一个人按不出两颗键;
    // 拿不到锁就说明有别的事在录,让掉这一下。
    va::Mic mic;
    if (!va::mic_mutex().try_lock()) {
        va::log_msg("麦克风正被听写占着,这一下不接");
        return false;
    }
    std::unique_lock<std::mutex> mic_hold(va::mic_mutex(), std::adopt_lock);
    if (!mic.open()) {
        va::log_msg("麦克风打不开(被别的进程占着?)");
        return false;
    }
    va::Downmixer dm;
    std::vector<int16_t> frame(1024 * 2);  // 1024 帧 ≈ 21ms,松手最多晚这么久才停
    std::vector<int16_t> chunk;
    bool io_ok = true;
    while (!g_quit.load()) {
        if (take_release()) break;
        const long n = mic.read_frames(frame.data(), 1024);
        if (n < 0) {
            va::log_msg("录音读失败:%d", (int)n);
            io_ok = false;
            break;
        }
        if (n == 0) continue;
        chunk.clear();
        dm.append(frame.data(), (size_t)n, chunk);
        if (!chunk.empty()) va::xz::feed(chunk.data(), chunk.size());
    }
    mic.close();
    return io_ok && !g_quit.load();
}

void session_loop() {
    for (;;) {
        bool force = false;
        {
            std::unique_lock<std::mutex> lk(g_mu);
            g_cv.wait(lk, [] { return g_quit.load() || !g_events.empty(); });
            if (g_quit.load()) return;
            const Trigger t = g_events.front();
            g_events.pop_front();
            if (!t.begin) continue;  // 没收到开始就来了个结束,丢掉
            force = t.force;
        }

        // 这一行以下是这台机器上「长按某颗键到底发生什么」的总开关,顺序和判据别随手改:
        //   0. 顶排 △(force)      → 小智。全局快捷键,编辑区里、任何 app 里都照叫;
        //                            **只有启动器例外**(那股 △ 长按归它自己重扫 app)。
        //   1. 前台在文本编辑区     → app 自己在录(它写了 edit_pid,也自己往听写 socket
        //                            发了 START,和这里无关)
        //   2. 前台是启动器         → 小智(下面那一整段)
        //   3. 其他 app             → 什么都不做。它们的听写是**自己发起的**(只有 app 知道
        //                            光标在不在输入框里),不从这里走;而「不在输入框里长按
        //                            空格」就该毫无反应。想在任何 app 里叫小智请用 △。
        // 设备上启动器装成 ~/Apps/launcher,所以这个判据是 "launcher"。
        if (!force) {
            if (va::edit_mode_active()) {
                // 前台正停在文本编辑区,长按空格是「录音转文字插进正文」——那是 app 自己的
                // 事,daemon 一插手就会一边插字一边叫小智。同一个 app 的列表页/设置页不在
                // 编辑区,长按空格照样归小智,所以这里判的是编辑区,不是 app 名字。
                va::log_msg("前台在文本编辑区,长按空格归它,不接管");
                continue;
            }
            const std::string fg = va::foreground_app();
            if (fg != "launcher") {
                va::log_msg("前台是 %s,长按空格不归小智", fg.empty() ? "(认不出)" : fg.c_str());
                continue;
            }
        } else {
            // 顶排 △ 是全局快捷键,但**启动器自己例外**:那股长按是「重扫 ~/Apps」——
            // launcher 的共用输入层把它派成 KEY_REFRESH 交给 grid 重扫,daemon 再叫一次
            // 小智就两件事撞一起了。所以只在非启动器里接。
            const std::string fg = va::foreground_app();
            if (fg == "launcher") {
                va::log_msg("前台是启动器,△ 长按归它重扫 app");
                continue;
            }
            va::log_msg("顶排 △ 长按,叫小智(前台 %s)", fg.empty() ? "(认不出)" : fg.c_str());
        }

        // 这一整轮走到哪一步都写进 state/phase,launcher 照着它画浮层 —— 不然长按之后
        // 界面上一点动静都没有,人不知道叫没叫上。phase 用机器可读的短词,给人看的
        // 那句话另外放 state/status(它同时也在设置页里显示)。
        va::state_set("phase", "connecting");
        va::state_set("status", "连接小智…");
        va::state_set("heard", "");
        va::state_set("reply", "");

        // 先把链路铺好再响提示音。反过来的话「嘟」一响用户就开口,而 TLS 握手还在路上,
        // 一句话会缺个开头。热连接时这步几乎不花时间,冷连接也就一两百毫秒,提示音晚
        // 这么点听不出来;但第一个字丢没丢是听得出来的。
        std::string err;
        if (!va::xz::begin(err)) {
            va::log_msg("叫不动小智:%s", err.c_str());
            va::state_set("phase", "error");
            va::state_set("status", "连不上小智:" + err);
            va::beep(400, 160);
            continue;
        }
        // 连接慢的时候用户可能已经松手了。这时候不该再往服务器送一段空音频 —— 那会
        // 白占一次识别,还可能换来一句「没听清」。当没按过。界面上还是要说一句,不然
        // 看起来和「按了没反应」一模一样。
        if (take_release()) {
            va::log_msg("刚连上就已经松手了,这一下不算");
            va::state_set("phase", "error");
            va::state_set("status", "松手太快,这句没听");
            va::xz::abort();
            continue;
        }
        va::beep(1200, 70);
        va::state_set("phase", "listening");
        va::state_set("status", "在听你说");

        if (!record_and_feed()) {
            va::state_set("phase", "error");
            va::state_set("status", "麦克风没读上");
            va::beep(400, 160);
            va::xz::abort();
            continue;
        }

        va::beep(800, 70);
        va::state_set("phase", "thinking");
        va::state_set("status", "等小智回话…");
        const va::xz::Reply rep = va::xz::finish();
        if (!rep.ok) {
            va::log_msg("小智没回上:%s", rep.error.c_str());
            va::state_set("phase", "error");
            va::state_set("status", "小智没回上:" + rep.error);
            va::beep(400, 160);
            continue;
        }
        if (!rep.heard.empty()) va::log_msg("听到:%s", rep.heard.c_str());
        if (!rep.text.empty()) va::log_msg("回复:%s", rep.text.c_str());
        // 语音在 finish() 收的过程中就已经边到边放完了 —— 这里不用再放一遍,不然同一
        // 句话会听两遍。没出声只可能是声卡被占着,或者这轮本来就没有语音。
        if (!rep.played && !rep.text.empty()) va::log_msg("这轮没放出声音");
        // phase 在开口那一刻(第一帧音频解码出来时)就已经翻成 reply 了。回话结束,
        // launcher 从这一刻起开始倒数留屏时间。
        va::state_set("phase", "idle");
    }
}

}  // namespace

int main() {
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    const char *env_dev = getenv("TYPIX_VOICE_DEVICE");
    const std::string device =
        env_dev && *env_dev ? std::string(env_dev) : std::string(TYPIX_KEYBOARD);

    va::log_msg("typix-voice-agent 起来了(配置 %s)", va::voice_dir().c_str());
    va::state_set("status", "未连接小智");
    // phase 是给 launcher 的浮层看的。上次要是被杀在会话中间,这几个文件还停在
    // listening/thinking 上,launcher 一读就会画出一块永远不走的浮层 —— 起来先清掉。
    va::state_set("phase", "");
    va::state_set("heard", "");
    va::state_set("reply", "");
    va::state_set("pid", std::to_string((long)getpid()));

    va::KeyWatchCallbacks cb;
    cb.on_hold_begin = [] { push_event(true, false); };
    cb.on_hold_end = [] { push_event(false, false); };
    if (!va::keywatch_start(device, cb)) {
        va::state_set("status", "找不到键盘");
        return 1;
    }

    // 顶排 △ 那条是**另一块节点**(Consumer Control),找不到不致命 —— 空格那条照常,
    // 只是「在别的 app 里叫小智」这个功能没了。
    const char *env_tri = getenv("TYPIX_VOICE_TRIANGLE_DEVICE");
    va::KeyWatchCallbacks tri;
    tri.on_hold_begin = [] { push_event(true, true); };
    tri.on_hold_end = [] { push_event(false, true); };
    va::keywatch_start_triangle(env_tri && *env_tri ? std::string(env_tri) : std::string(), tri);

    // 听写服务:app 在输入框里长按空格,连 ~/.typix-voice/sock 过来。起不来(比如已经有
    // 一个在跑)不是致命错 —— app 那边连不上就退化成「没有听写」。
    va::dictation_start_server();

    // 开机先自己去问一次 OTA,好让 launcher 不用等人长按一次空格就知道该显示「就绪」
    // 还是那 6 位激活码。丢在一边的线程里跑,免得 HTTPS 慢时挡着长按(两边都走
    // ota_get 里那把锁,不会打架)。
    std::thread probe([] {
        std::string err;
        if (!va::xz::probe(err)) va::log_msg("开机探测小智失败:%s", err.c_str());
    });

    std::thread session(session_loop);
    // MCP 接入点是另一条独立的常连 WS(设备当 server,让云侧来调本机的工具),
    // 和语音那条按需连的链路互不相干。地址没配就自己空转等着,不会碍事。
    va::mcp::start();
    {
        std::unique_lock<std::mutex> lk(g_mu);
        g_cv.wait(lk, [] { return g_quit.load(); });
    }

    va::log_msg("准备退出");
    va::keywatch_stop();
    va::dictation_stop_server();
    g_cv.notify_all();
    session.join();
    va::mcp::stop();
    probe.join();
    va::xz::shutdown();
    va::state_set("status", "");
    va::state_set("pid", "0");
    va::log_msg("退出");
    return 0;
}
