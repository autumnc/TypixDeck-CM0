#include "input.h"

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
constexpr int APP_KEY_SHIFT_UP = 0x90;
constexpr int APP_KEY_SHIFT_DOWN = 0x91;
constexpr int APP_KEY_SHIFT_LEFT = 0x92;
constexpr int APP_KEY_SHIFT_RIGHT = 0x93;
constexpr int APP_KEY_PAGE_UP = 0xA0;
constexpr int APP_KEY_PAGE_DOWN = 0xA1;
constexpr int APP_KEY_SEARCH = 0xA2;
constexpr int APP_KEY_POWER = 0xA6;
constexpr int APP_KEY_QUIT = 0xA7;
constexpr int APP_KEY_BRI_UP = 0xA8;
constexpr int APP_KEY_BRI_DOWN = 0xA9;
}  // namespace

// app.cpp 的投键口。只往一把自己的互斥锁保护的数组里塞一个 int,全程不碰 LVGL ——
// 输入线程上唯一安全的事情就是这个。
void app_post_key(int key);

struct InputState {
    bool shift = false;
    bool ctrl = false;
    bool alt = false;
    bool left_shift_down = false;
    bool left_shift_used = false;
};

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
    // 键位分别是 KC_VOLU / KC_VOLD / KC_BRIU / KC_BRID)。这台机器没有音量服务,四个
    // Consumer 键本来就是死的,按用户要求挪作他用:
    //   ✕(KC_VOLD)→ 短按 Esc(返回),长按电源菜单。长按由 input_thread 自己掐表:
    //                这块接口不报 EV_REP,内核不会生成 value==2 的自动重复。
    //   △(KC_VOLU)→ 存进度并回启动器。
    //   ◯/⬠(KC_BRIU/KC_BRID)→ 背光加减,和 pjournal 的约定一致。
    if(code == KEY_VOLUMEDOWN) return 0;  // ✕ 由 input_thread 单独处理
    if(code == KEY_VOLUMEUP) return APP_KEY_QUIT;
    if(code == KEY_BRIGHTNESSUP) return APP_KEY_BRI_UP;
    if(code == KEY_BRIGHTNESSDOWN) return APP_KEY_BRI_DOWN;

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
    // 阅读页的左右键是翻页 —— 只有带了 Shift 的才是「扩选一个字」,所以这两组
    // 得是两个不同的键码,界面层没法回头问「刚才按没按 Shift」。
    case KEY_UP: return st.shift ? APP_KEY_SHIFT_UP : APP_KEY_UP;
    case KEY_DOWN: return st.shift ? APP_KEY_SHIFT_DOWN : APP_KEY_DOWN;
    case KEY_LEFT: return st.shift ? APP_KEY_SHIFT_LEFT : APP_KEY_LEFT;
    case KEY_RIGHT: return st.shift ? APP_KEY_SHIFT_RIGHT : APP_KEY_RIGHT;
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

static void dispatch_key(int key) {
    if(!key) return;
    app_post_key(key);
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
            continue;
        }
        if(ev.code == KEY_LEFTALT || ev.code == KEY_RIGHTALT) {
            st.alt = down;
            continue;
        }
        if(!down) continue;
        if(st.left_shift_down) st.left_shift_used = true;
        if(st.ctrl && st.alt) continue;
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
