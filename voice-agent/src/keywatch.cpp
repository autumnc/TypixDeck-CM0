#include "keywatch.h"

#include "log.h"

#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace va {
namespace {

std::vector<std::thread> g_threads;
std::atomic<bool> g_stop{false};

// △ 在 Consumer Control 节点上,Ctrl 在键盘节点上 —— 两条线程各读各的 fd,所以
// 「按住 Ctrl 长按 △」这条判断得靠一个跨线程的共用标志(和 pjournal 的 linux_input.cpp
// 里那个 g_ctrl_held 是同一个道理)。只有空格那条线程会写它。
std::atomic<bool> g_ctrl_held{false};

int64_t now_ms() {
    timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

bool has_key(int fd, int code) {
    unsigned long bits[(KEY_MAX / 8 / sizeof(long)) + 1];

    memset(bits, 0, sizeof bits);
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof bits), bits) < 0) return false;
    return (bits[code / (8 * sizeof(long))] >> (code % (8 * sizeof(long)))) & 1UL;
}

// 这台节点认不认空格和字母键。两个都要:只认 KEY_A 的是普通键盘,只认 KEY_SPACE 的
// 可能是电源键之类,都不该拿来当「长按空格」的输入源。
bool is_keyboard_fd(int fd) { return has_key(fd, KEY_SPACE) && has_key(fd, KEY_A); }

// 顶排 △/✕/◯/⬠ 四颗都在这块 Consumer Control 接口上。**四颗的码位要一起认**:
// 这台机器上还有两块节点也带 KEY_VOLUMEUP —— 键盘本体(event0,它的音量键和 △ 无关,
// 靠 !KEY_A 排掉)和 vc4-hdmi(event3,HDMI 那套 Consumer 键,没有亮度码位)。
// 只认音量上下的话,event3 会先被扫到,△ 就永远没反应。
bool is_consumer_fd(int fd) {
    return has_key(fd, KEY_VOLUMEUP) && has_key(fd, KEY_VOLUMEDOWN) &&
           has_key(fd, KEY_BRIGHTNESSUP) && has_key(fd, KEY_BRIGHTNESSDOWN) && !has_key(fd, KEY_A);
}

// 无条件打开(不作能力判断),给调用方决定要不要用。
int open_dev(const std::string &path) {
    return open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
}

void fire(const std::function<void()> &f) {
    if (f) f();
}

std::string scan_for(bool (*match)(int)) {
    for (int i = 0; i < 32; i++) {
        const std::string path = "/dev/input/event" + std::to_string(i);
        const int fd = open_dev(path);
        if (fd < 0) continue;
        const bool ok = match(fd);
        close(fd);
        if (ok) return path;
    }
    return std::string();
}

// 打开 device(空了或不合格就扫)。返回 fd(失败 -1)和实际用的路径。
int open_watch(const std::string &device, bool (*match)(int), std::string *used) {
    if (!device.empty()) {
        const int fd = open_dev(device);
        if (fd >= 0 && match(fd)) {
            *used = device;
            return fd;
        }
        if (fd >= 0) close(fd);
    }
    const std::string found = scan_for(match);
    if (found.empty()) return -1;
    const int fd = open_dev(found);
    if (fd < 0) return -1;
    *used = found;
    return fd;
}

void watch_loop(int fd, KeyWatchCallbacks cb) {
    bool space_down = false, fired = false;
    int64_t down_at = 0;
    bool ctrl = false, shift = false, alt = false, meta = false;

    for (;;) {
        pollfd pf {fd, POLLIN, 0};
        const int r = poll(&pf, 1, 50);
        if (g_stop.load()) break;
        if (r < 0 && errno != EINTR) break;

        if (r > 0) {
            input_event ev {};
            while (read(fd, &ev, sizeof ev) == (ssize_t)sizeof ev) {
                if (ev.type != EV_KEY) continue;
                const bool down = ev.value != 0;
                switch (ev.code) {
                    case KEY_LEFTCTRL:
                    case KEY_RIGHTCTRL:
                        ctrl = down;
                        g_ctrl_held = down;  // △ 那条线程要读
                        continue;
                    case KEY_LEFTSHIFT:
                    case KEY_RIGHTSHIFT:
                        shift = down;
                        continue;
                    case KEY_LEFTALT:
                    case KEY_RIGHTALT:
                        alt = down;
                        continue;
                    case KEY_LEFTMETA:
                    case KEY_RIGHTMETA:
                        meta = down;
                        continue;
                    default:
                        break;
                }
                if (ev.code != KEY_SPACE) continue;

                if (ev.value == 1) {
                    space_down = true;
                    fired = false;
                    down_at = now_ms();
                } else if (ev.value == 0) {
                    if (fired) fire(cb.on_hold_end);
                    space_down = false;
                    fired = false;
                }
                // value == 2 是内核的自动重复,只说明键还按着,**不代表「按住够久了」**。
                // 触发点一律听下面那个掐表的:照自动重复触发就等于阈值形同虚设 ——
                // 这块 KeebDeck 键盘的重复 delay 约 250ms,500ms 会被缩成 250ms。
            }
        }

        // 长按判定:自己掐表(和节点报不报 EV_REP 无关)。Ctrl/Shift/Alt/Meta 的组合
        // 一律不算 —— 那是输入法开关之类,归 app 那侧,否则会一边切输入法一边叫小智。
        if (space_down && !fired && !ctrl && !shift && !alt && !meta &&
            now_ms() - down_at >= kHoldMs) {
            fired = true;
            fire(cb.on_hold_begin);
        }
    }
}

// 顶排 △:短按「回到启动器」由各 app 的共用输入层自己发(它也在掐同一个 500ms 表),
// 这里只管长按。加 Ctrl 的 △ 是开关背光,同样归 app 那侧 —— 按下那一刻的 Ctrl 状态
// 定下来(和共用输入层捕获 volup_ctrl 的时机一致),按住的过程中再按 Ctrl 不算。
void triangle_loop(int fd, KeyWatchCallbacks cb) {
    bool down = false, fired = false, ctrl_at_press = false;
    int64_t down_at = 0;

    for (;;) {
        pollfd pf {fd, POLLIN, 0};
        const int r = poll(&pf, 1, 50);
        if (g_stop.load()) break;
        if (r < 0 && errno != EINTR) break;

        // 和 input_thread 一样,每次醒来都查一遍计时:这块接口不发自动重复,超时是唯一
        // 唤醒源,所以两种写法等价;但 uinput 造的测试设备会按 ~33ms 连发 value==2,
        // 那就只能靠这里兜住。
        if (down && !fired && !ctrl_at_press && now_ms() - down_at >= kHoldMs) {
            fired = true;
            fire(cb.on_hold_begin);
        }
        if (r <= 0) continue;
        if (pf.revents & (POLLERR | POLLHUP | POLLNVAL)) break;

        input_event ev {};
        while (read(fd, &ev, sizeof ev) == (ssize_t)sizeof ev) {
            if (ev.type != EV_KEY || ev.code != KEY_VOLUMEUP) continue;
            if (ev.value == 1) {
                down = true;
                fired = false;
                ctrl_at_press = g_ctrl_held.load();
                down_at = now_ms();
            } else if (ev.value == 0) {
                if (fired) fire(cb.on_hold_end);
                down = false;
                fired = false;
            }
        }
    }
}

}  // namespace

std::string keywatch_find_keyboard() { return scan_for(is_keyboard_fd); }

std::string keywatch_find_consumer() { return scan_for(is_consumer_fd); }

bool keywatch_start(const std::string &device, KeyWatchCallbacks cb) {
    std::string used;
    const int fd = open_watch(device, is_keyboard_fd, &used);
    if (fd < 0) {
        log_msg("找不到带空格的键盘(配置的 %s 也打不开)",
                device.empty() ? "(未配置)" : device.c_str());
        return false;
    }

    log_msg("盯着 %s 的空格长按(阈值 %dms)", used.c_str(), kHoldMs);
    g_stop = false;
    g_threads.emplace_back(watch_loop, fd, cb);
    return true;
}

bool keywatch_start_triangle(const std::string &device, KeyWatchCallbacks cb) {
    std::string used;
    const int fd = open_watch(device, is_consumer_fd, &used);
    if (fd < 0) {
        log_msg("找不到顶排 △ 那块 Consumer 节点(配置的 %s 也打不开)",
                device.empty() ? "(未配置)" : device.c_str());
        return false;
    }

    log_msg("盯着 %s 的 △ 长按(阈值 %dms)", used.c_str(), kHoldMs);
    g_stop = false;
    g_threads.emplace_back(triangle_loop, fd, cb);
    return true;
}

void keywatch_stop() {
    g_stop = true;
    for (auto &t : g_threads)
        if (t.joinable()) t.join();
    g_threads.clear();
}

}  // namespace va
