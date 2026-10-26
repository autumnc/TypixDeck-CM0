#include "input.h"

#include <lvgl.h>
#include <src/osal/lv_os.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>

#include "backlight.h"

// 这份表必须和 include/key_codes.h 的 AppKey 逐位一致。不能直接 include 那个头:
// linux/input.h 里 KEY_UP / KEY_HOME / KEY_POWER 全是宏,和枚举名撞车。
// 上游 pjournal 的 linux_input.cpp 也是这么绕开的。
namespace {
constexpr int APP_KEY_UP = 0x80;
constexpr int APP_KEY_DOWN = 0x81;
constexpr int APP_KEY_LEFT = 0x82;
constexpr int APP_KEY_RIGHT = 0x83;
constexpr int APP_KEY_IME_TOGGLE = 0x84;
constexpr int APP_KEY_CTRL_ENTER = 0x85;
constexpr int APP_KEY_LSHIFT_TAP = 0x8D;
constexpr int APP_KEY_HOME = 0x8E;
constexpr int APP_KEY_END = 0x8F;
constexpr int APP_KEY_PAGE_UP = 0xA0;
constexpr int APP_KEY_PAGE_DOWN = 0xA1;
constexpr int APP_KEY_SEARCH = 0xA2;
constexpr int APP_KEY_POWER = 0xA6;
constexpr int APP_KEY_VOLUME_UP = 0xA7;
constexpr int APP_KEY_VOLUME_DOWN = 0xA8;
}  // namespace

extern "C" void app_handle_key(int key);

struct InputState {
    bool shift = false;
    bool ctrl = false;
    bool alt = false;
    bool left_shift_down = false;
    bool left_shift_used = false;
};

// Ctrl 走键盘节点(event0)、顶排四个键走 Consumer 节点(event2),两条 input_thread
// 各有各的 InputState —— 看 event2 的那条里 st.ctrl 永远是 false。所以判断「Ctrl 按着
// 没」只能靠这个进程级的旗子。
static std::atomic<bool> g_ctrl_held{false};

static long long now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// 字母键在 input 码里是分三段排的(Q..P 是 16..25,A..L 是 30..38,Z..M 是 44..50),
// 按 KEY_A 等差推出来的字符是错的,必须查表。
static int letter_of(int code) {
    static const char qrow[] = "qwertyuiop";
    static const char arow[] = "asdfghjkl";
    static const char zrow[] = "zxcvbnm";
    if(code >= KEY_Q && code <= KEY_P) return qrow[code - KEY_Q];
    if(code >= KEY_A && code <= KEY_L) return arow[code - KEY_A];
    if(code >= KEY_Z && code <= KEY_M) return zrow[code - KEY_Z];
    return 0;
}

static int shifted_digit(int code) {
    switch(code) {
    case KEY_1: return '!';
    case KEY_2: return '@';
    case KEY_3: return '#';
    case KEY_4: return '$';
    case KEY_5: return '%';
    case KEY_6: return '^';
    case KEY_7: return '&';
    case KEY_8: return '*';
    case KEY_9: return '(';
    case KEY_0: return ')';
    default: return 0;
    }
}

static int map_key(int code, const InputState &st) {
    // 顶排四个方块键走 Consumer Control 接口(固件里是 QMK keymap 的 (0,2)(0,3)(0,7)(0,8),
    // 键位分别是 KC_VOLU / KC_VOLD / KC_BRIU / KC_BRID)。这台机器没有音量与亮度服务,
    // 四个 Consumer 键本来就是死的,按用户要求挪作他用:
    //   ✕(KC_VOLD)→ 短按 Esc(返回),长按退出。长按由 input_thread 自己掐表:
    //                这块接口不报 EV_REP,内核不会生成 value==2 的自动重复。
    //   △(KC_VOLU)→ 直接退出(回启动器)。
    //   ◯/⬠(KC_BRIU/KC_BRID)→ 音量加减。这台机器没有亮度服务,这两个键本来也
    //                 是死的,按用户要求当音量键用。
    if(code == KEY_VOLUMEDOWN) return 0;  // ✕ 由 input_thread 单独处理
    if(code == KEY_VOLUMEUP) return APP_KEY_POWER;
    if(code == KEY_BRIGHTNESSUP) return APP_KEY_VOLUME_UP;
    if(code == KEY_BRIGHTNESSDOWN) return APP_KEY_VOLUME_DOWN;

    if(st.ctrl) {
        if(code == KEY_SPACE) return APP_KEY_IME_TOGGLE;
        if(code == KEY_ENTER) return APP_KEY_CTRL_ENTER;
        if(code == KEY_SLASH) return APP_KEY_SEARCH;
        if(code == KEY_HOME) return APP_KEY_PAGE_UP;
        if(code == KEY_END) return APP_KEY_PAGE_DOWN;
        int c = letter_of(code);
        if(c) return c - 'a' + 1;
    }
    switch(code) {
    case KEY_UP: return APP_KEY_UP;
    case KEY_DOWN: return APP_KEY_DOWN;
    case KEY_LEFT: return APP_KEY_LEFT;
    case KEY_RIGHT: return APP_KEY_RIGHT;
    case KEY_HOME: return APP_KEY_HOME;
    case KEY_END: return APP_KEY_END;
    case KEY_PAGEUP: return APP_KEY_PAGE_UP;
    case KEY_PAGEDOWN: return APP_KEY_PAGE_DOWN;
    case KEY_ESC: return 27;
    case KEY_BACKSPACE: return 8;
    case KEY_DELETE: return 127;
    case KEY_ENTER: return '\n';
    case KEY_TAB: return '\t';
    case KEY_SPACE: return ' ';
    case KEY_MINUS: return st.shift ? '_' : '-';
    case KEY_EQUAL: return st.shift ? '+' : '=';
    case KEY_LEFTBRACE: return st.shift ? '{' : '[';
    case KEY_RIGHTBRACE: return st.shift ? '}' : ']';
    case KEY_BACKSLASH: return st.shift ? '|' : '\\';
    case KEY_SEMICOLON: return st.shift ? ':' : ';';
    case KEY_APOSTROPHE: return st.shift ? '"' : '\'';
    case KEY_GRAVE: return st.shift ? '~' : '`';
    case KEY_COMMA: return st.shift ? '<' : ',';
    case KEY_DOT: return st.shift ? '>' : '.';
    case KEY_SLASH: return st.shift ? '?' : '/';
    default: break;
    }
    int ch = letter_of(code);
    if(ch) return st.shift ? ch - 32 : ch;
    if(code >= KEY_1 && code <= KEY_0) {
        int shifted = shifted_digit(code);
        if(st.shift && shifted) return shifted;
        if(code == KEY_0) return '0';
        return '1' + code - KEY_1;
    }
    return 0;
}

// 长按 ✕ 的判定要自己掐表(这块接口不发自动重复),所以短按的 Esc 得等松手才补发。
static constexpr long long POWER_HOLD_MS = 500;

static void dispatch_key_async(void *p) {
    app_handle_key((int)(intptr_t)p);
}

static void dispatch_key(int key) {
    if(!key) return;
    // 这里跑在输入线程上,而 lv_async_call → lv_timer_create → lv_ll_ins_head 是往
    // lv_timer_handler 正在遍历的那条定时器链表里**无锁插节点**(lv_timer_handler 全程
    // 握着 lv_lock)。键盘 + 摇杆 + 顶排三条线程同时在按,链表被改坏的几率不低,
    // 表现为 lv_timer_handler 里遍历走不出来 —— 界面冻死、进程还活着。
    // 必须和 lv_timer_handler 用同一把锁。
    lv_lock();
    lv_async_call(dispatch_key_async, (void *)(intptr_t)key);
    lv_unlock();
}

static void input_thread(std::string device) {
    int fd = open(device.c_str(), O_RDONLY | O_CLOEXEC);
    if(fd < 0) return;
    InputState st;
    bool vold_down = false;
    bool vold_fired = false;
    long long vold_at = 0;
    input_event ev {};
    for(;;) {
        pollfd pf {};
        pf.fd = fd;
        pf.events = POLLIN;
        const int pr = poll(&pf, 1, 50);
        if(pr < 0) {
            if(errno == EINTR) continue;
            break;
        }
        // 每次醒来都查一遍计时,不能只在 pr==0(超时)那支里查:只要有别的流量把
        // poll 一直唤醒,超时那支就永远轮不到。
        if(vold_down && !vold_fired && now_ms() - vold_at >= POWER_HOLD_MS) {
            vold_fired = true;
            dispatch_key(APP_KEY_POWER);
        }
        if(pr == 0) continue;
        if(pf.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
        // 读失败就直接收摊:非 event 设备的 fd 读一下就走,继续转圈会变成 poll
        // 一直报可读的空转烧 CPU。
        const ssize_t n = read(fd, &ev, sizeof(ev));
        if(n != (ssize_t)sizeof(ev)) {
            if(n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            break;
        }
        if(ev.type != EV_KEY) continue;
        const bool down = ev.value != 0;
        // 熄屏状态下,顶排四个方块键先当「唤醒」用:按下那一下把背光点亮,这四码的
        // 其余事件(重复 / 松手)一并吞掉,不执行它原本的动作(退出 / 音量)。判据只看
        // backlight_is_off(),也就是 Ctrl+△ 灭掉的那种黑屏。
        // 这段必须排在下面 ✕ 的长按掐表之前:长按也要拦住,否则熄屏时按住 ✕ 过 500ms
        // 照样会退出。
        if(backlight_is_off() &&
           (ev.code == KEY_VOLUMEDOWN || ev.code == KEY_VOLUMEUP ||
            ev.code == KEY_BRIGHTNESSUP || ev.code == KEY_BRIGHTNESSDOWN)) {
            if(ev.value == 1) backlight_toggle_power();
            vold_down = false;
            continue;
        }
        if(ev.code == KEY_VOLUMEDOWN) {
            if(ev.value == 0) {
                if(vold_down && !vold_fired) dispatch_key(27);
                vold_down = false;
            } else if(ev.value == 1) {
                vold_down = true;
                vold_fired = false;
                vold_at = now_ms();
            }
            continue;
        }
        if(ev.code == KEY_LEFTSHIFT) {
            if(down) {
                st.left_shift_down = true;
                st.left_shift_used = false;
                st.shift = true;
            } else {
                // 单独轻点左 Shift = 确认(省得拇指离开方向键区去够 Enter)。
                if(st.left_shift_down && !st.left_shift_used) dispatch_key(APP_KEY_LSHIFT_TAP);
                st.left_shift_down = false;
                st.shift = false;
            }
            continue;
        }
        if(ev.code == KEY_RIGHTSHIFT) {
            st.shift = down;
            continue;
        }
        if(ev.code == KEY_LEFTCTRL || ev.code == KEY_RIGHTCTRL) {
            st.ctrl = down;
            g_ctrl_held.store(down);
            continue;
        }
        if(ev.code == KEY_LEFTALT || ev.code == KEY_RIGHTALT) {
            st.alt = down;
            continue;
        }
        if(!down) continue;
        if(st.left_shift_down) st.left_shift_used = true;
        if(st.ctrl && st.alt) continue;
        // Ctrl+△(KEY_VOLUMEUP,就是平时「退出」那个键)= 开关屏幕背光,听歌时省电用。
        // △ 平时派 APP_KEY_POWER 退出,按住 Ctrl 时改成灭屏 / 亮屏就地做掉,不往界面
        // 派事件 —— 灭屏本身就是反馈。判据必须带 g_ctrl_held,理由见上。
        // 灭掉之后靠顶排任意一键点亮(见上面那段)。
        if(ev.code == KEY_VOLUMEUP && (st.ctrl || g_ctrl_held.load())) {
            backlight_toggle_power();
            continue;
        }
        dispatch_key(map_key(ev.code, st));
    }
    close(fd);
}

bool input_start(const std::string &device) {
    if(device.empty()) return false;
    if(access(device.c_str(), R_OK) != 0) return false;
    std::thread(input_thread, device).detach();
    return true;
}

void input_start_list(const std::string &list) {
    if(list.empty()) return;
    std::stringstream ss(list);
    std::string device;
    while(std::getline(ss, device, ',')) {
        const size_t first = device.find_first_not_of(" \t");
        const size_t last = device.find_last_not_of(" \t");
        if(first == std::string::npos) continue;
        input_start(device.substr(first, last - first + 1));
    }
}
