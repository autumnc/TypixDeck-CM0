#include "linux_input.h"

#include "backlight.h"
#include "linux_console.h"
#include "linux_volume.h"

#include <lvgl.h>
#include <src/osal/lv_os.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/kd.h>
#include <mutex>
#include <poll.h>
#include <string>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <thread>
#include <unistd.h>

extern "C" void app_ui_handle_key(int key);
extern "C" void app_ui_request_quit();
extern "C" bool app_ui_is_main_screen();
extern "C" bool app_ui_voice_hold_begin();
extern "C" void app_ui_voice_hold_end();

static constexpr int APP_KEY_UP = 0x80;
static constexpr int APP_KEY_DOWN = 0x81;
static constexpr int APP_KEY_LEFT = 0x82;
static constexpr int APP_KEY_RIGHT = 0x83;
static constexpr int APP_KEY_IME_TOGGLE = 0x84;
static constexpr int APP_KEY_CTRL_ENTER = 0x85;
static constexpr int APP_KEY_SHIFT_UP = 0x86;
static constexpr int APP_KEY_SHIFT_DOWN = 0x87;
static constexpr int APP_KEY_SHIFT_LEFT = 0x88;
static constexpr int APP_KEY_SHIFT_RIGHT = 0x89;
static constexpr int APP_KEY_CTRL_I = 0x8A;
static constexpr int APP_KEY_FULLWIDTH_TOGGLE = 0x8B;
static constexpr int APP_KEY_TRAD_TOGGLE = 0x8C;
static constexpr int APP_KEY_LSHIFT_TAP = 0x8D;
static constexpr int APP_KEY_HOME = 0x8E;
static constexpr int APP_KEY_END = 0x8F;
static constexpr int APP_KEY_FILE_BASE = 0x90;
static constexpr int APP_KEY_UNORDERED_LIST = 0x9A;  // Ctrl+-:下一行插入无序列表
static constexpr int APP_KEY_ORDERED_LIST = 0x9B;    // Ctrl+0:插入有序列表
static constexpr int APP_KEY_PAGE_UP = 0xA0;
static constexpr int APP_KEY_PAGE_DOWN = 0xA1;
static constexpr int APP_KEY_SEARCH = 0xA2;
static constexpr int APP_KEY_HELP = 0xA3;
static constexpr int APP_KEY_REDO = 0xA4;
static constexpr int APP_KEY_IM_SWITCH = 0xA5;
static constexpr int APP_KEY_POWER = 0xA6;
static constexpr int APP_KEY_BACKLIGHT_UP = 0xA7;
static constexpr int APP_KEY_BACKLIGHT_DOWN = 0xA8;
static constexpr int APP_KEY_BACK_TO_LAUNCHER = 0xA9;
static constexpr int APP_KEY_VOLUME_UP = 0xAA;
static constexpr int APP_KEY_VOLUME_DOWN = 0xAB;
static constexpr int APP_KEY_REFRESH = 0xAC;
// 从 pjournal-lvgl 移植(与 include/key_codes.h 的 KEY_WIN_V 一致)。本机没有 Win 键,
// 用 Alt+V 代替。
static constexpr int APP_KEY_WIN_V = 0xAD;
static constexpr int APP_KEY_CTRL_J = 0xAE;  // Ctrl+J:AI 聊天新建会话
static constexpr int APP_KEY_CTRL_H = 0xAF;  // Ctrl+H:显示/隐藏 AI 会话列表
static constexpr int APP_KEY_ALT_W = 0xB6;   // Alt+W:模板日记取天气
static constexpr int APP_KEY_MD_TOGGLE = 0xB7;  // Ctrl+M:开关 Markdown 实时渲染
static constexpr int APP_KEY_TOC = 0xB8;        // Alt+O:大纲目录(TOC)
static constexpr int APP_KEY_F11 = 0xB9;           // F11:WiFi 电源快捷开关
static constexpr int APP_KEY_ALT_I = 0xBA;         // Alt+I:打开灵感面板
static constexpr int APP_KEY_ALT_Z = 0xBB;         // Alt+Z:折叠/展开标题
static constexpr int APP_KEY_INLINE_CODE = 0xBC;   // Ctrl+@:选中文字代码化
static constexpr int APP_KEY_STRIKE = 0xBD;        // Ctrl+^:选中文字加删除线
static constexpr int APP_KEY_HEADING_BASE = 0xC0;  // Ctrl+1..6:当前行设为 1..6 级标题
// 修饰键单击(与 include/key_codes.h 的 KEY_MOD_TAP_* 一致):输入法拿它当字母选字键
static constexpr int APP_KEY_MOD_TAP_LCTRL = 0xB0;
static constexpr int APP_KEY_MOD_TAP_LGUI = 0xB1;
static constexpr int APP_KEY_MOD_TAP_LALT = 0xB2;
static constexpr int APP_KEY_MOD_TAP_RALT = 0xB3;
static constexpr int APP_KEY_MOD_TAP_RGUI = 0xB4;
static constexpr int APP_KEY_MOD_TAP_RCTRL = 0xB5;

static void dispatch_key(int key);

// 修饰键 evdev code → 单击事件码;不是可单击修饰键返回 0
static int modifier_tap_key(int code) {
    switch(code) {
    case KEY_LEFTCTRL: return APP_KEY_MOD_TAP_LCTRL;
    case KEY_RIGHTCTRL: return APP_KEY_MOD_TAP_RCTRL;
    case KEY_LEFTALT: return APP_KEY_MOD_TAP_LALT;
    case KEY_RIGHTALT: return APP_KEY_MOD_TAP_RALT;
    case KEY_LEFTMETA: return APP_KEY_MOD_TAP_LGUI;
    case KEY_RIGHTMETA: return APP_KEY_MOD_TAP_RGUI;
    default: return 0;
    }
}

struct TapState {
    int code = 0;       // 按住的 evdev code,0 = 没按
    bool used = false;  // 按住期间按过别的键,抬起时不能再算单击
};

static void handle_tap_modifier(TapState &tap, int code, bool down) {
    if(down) {
        tap.code = code;
        tap.used = false;
    } else if(tap.code == code) {
        if(!tap.used) dispatch_key(modifier_tap_key(code));
        tap.code = 0;
    }
}

struct InputState {
    bool shift = false;
    bool ctrl = false;
    bool alt = false;
    bool left_shift_down = false;
    bool left_shift_used = false;
    TapState ctrl_tap;
    TapState alt_tap;
    TapState gui_tap;
};

// 控制台这条路上,tty 只送出按 K_XLATE 键表翻译后的字节,修饰键的信息到这里就丢了:
// Shift+Space 和裸空格一样是 0x20,Ctrl+Shift+F 和 Ctrl+F 一样是 0x06。所以另开线程直接
// 读输入设备,把修饰键状态记下来,补发那几个 tty 表达不出来的组合键,同时让 tty 线程把
// 重复的那一个字节丢掉。两个线程共享这几个标志,必须用原子量。
static std::atomic<bool> g_shift_held{false};
static std::atomic<bool> g_ctrl_held{false};
static std::atomic<bool> g_alt_held{false};   // Alt/Win 组合键在 tty 那头变成 ESC 前缀,靠这里补
static std::atomic<bool> g_gui_held{false};
static std::atomic<bool> g_modifier_tap_live{false};
// 按住 Ctrl 时最近按下/按着的原始键码:用来分辨 tty 字节撞车的组合(Ctrl+3 的 ESC)。
static std::atomic<int> g_ctrl_last_key{0};

// 长按转符号要在两个线程之间对表。控制台线程(console_input_thread)只拿得到键表
// 翻译后的字节,分不出「敲一下」和「按住不放」;键盘那一路(console_modifier_thread
// 读 /dev/input/event*)拿得到真正的按下/重复/松开事件。于是由键盘那一路判定,把
// 结论告诉控制台线程:
//   g_hold_char  —— 正在被盯着的键会吐出来的字符(小写),0 表示没在盯。
//   g_hold_fired —— 这个键已经判成长按、符号也发出去了,它后面连发的字节都作废。
//                   松手时不清,留到下一次按下才复位:tty 那边可能正压着最后那个
//                   重复字节等结论,早一步清了它就会被当成普通字符放出去。
static std::atomic<int> g_hold_char{0};
static std::atomic<bool> g_hold_fired{false};

static long long now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// 长按的判定要等这一小会儿:键盘那一路和 tty 这两条路是各自独立的内核投递路径,
// 实测同一个重复事件到达两个线程的时间差只有 1ms 上下、先后还会来回翻,所以光看
// 谁先到是判不准的。压住 30ms 再决定,两边的先后就无所谓了。
static constexpr long long HOLD_DEFER_MS = 30;

// 长按一个键 = 按住 Sym 再按同一个键。符号是键盘固件在 [_SYM] 层里合成的(见
// TypixDeck-keyboard-firmware 的 keymaps/default/keymap.c),主机这边只收得到合成
// 之后的字节,看不到物理键位,只能照抄一份同样的表。不在表里的键长按就是普通连发。
static int long_press_symbol(int code) {
    switch(code) {
    case KEY_Q: return '/';
    case KEY_W: return '?';
    case KEY_E: return '`';
    case KEY_R: return '~';
    case KEY_T: return '-';
    case KEY_Y: return '_';
    case KEY_U: return '=';
    case KEY_I: return '+';
    case KEY_S: return ',';
    case KEY_D: return '.';
    case KEY_F: return '\\';
    case KEY_G: return '|';
    case KEY_H: return '[';
    case KEY_J: return ']';
    case KEY_K: return '{';
    case KEY_L: return '}';
    case KEY_V: return '<';
    case KEY_B: return '>';
    case KEY_N: return '\'';
    case KEY_M: return '"';
    default: return 0;
    }
}

static int lower_byte(uint8_t ch) { return (ch >= 'A' && ch <= 'Z') ? ch + 32 : ch; }

static bool console_byte_swallowed(uint8_t ch) {
    // Ctrl+Enter 吐出来的是 0x0d,和光按回车一模一样 —— 内核默认键表里 ctrl_map[28] 和
    // plain_map[28] 存的是同一个 K_ENTER(defkeymap.c_shipped),fn_enter() 也无条件
    // put_queue(13)。所以「按着 Ctrl 时来的这个换行」只能在字节这一侧吞掉,含 Ctrl 的
    // 那个组合由 console_modifier_thread 从 evdev 补发 APP_KEY_CTRL_ENTER。
    if(g_ctrl_held.load() && ch == '\r') return true;
    // Ctrl+H/Ctrl+I/Ctrl+J 的 tty 字节是 0x08/0x09/0x0A,会撞退格/Tab/回车;
    // 真正的组合键由 console_modifier_thread 补发专用码(见下),这里的重复字节丢掉。
    if(g_ctrl_held.load() && (ch == 0x08 || ch == 0x09 || ch == 0x0A)) return true;
    // Ctrl+4/5/6 的 tty 字节是 0x1c/0x1d/0x1f;真正的标题切换由修饰键线程按原始键码补发。
    if(g_ctrl_held.load() && (ch == 0x1c || ch == 0x1d || ch == 0x1f)) return true;
    // Alt+W/Alt+V/Alt+O:tty 可能只翻译出裸 'w'/'v'/'o',真正的事件由 console_modifier_thread
    // 从 evdev 补发(见下),这里的重复字符丢掉。
    if((g_alt_held.load() || g_gui_held.load()) &&
       (ch == 'v' || ch == 'V' || ch == 'w' || ch == 'W' || ch == 'o' || ch == 'O' ||
        ch == 'i' || ch == 'I' || ch == 'z' || ch == 'Z'))
        return true;
    if(!g_modifier_tap_live.load() || !g_shift_held.load()) return false;
    if(ch == ' ') return true;
    return g_ctrl_held.load() && (ch == 0x06 || ch == 0x1A || ch == 0x1F);
}

// 快捷编辑文件槽位:F1→1.txt … F9→9.txt,F10→0.txt。入参是 1..10 的键序号。
static int fkey_file_slot(int fkey_no) { return fkey_no % 10; }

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

static int map_key(int code, const InputState &st) {
    // 顶排四个方块键走 Consumer Control 接口(固件里是 QMK keymap 的 (0,2)(0,3)(0,7)(0,8),
    // 键位分别是 KC_VOLU / KC_VOLD / KC_BRIU / KC_BRID)。这台机器没有音量与亮度服务,
    // 四个 Consumer 键本来就是死的,按用户要求挪作他用:
    //   ✕(KC_VOLD)→ 短按 Esc(返回),长按发 APP_KEY_POWER(电源菜单,只有启动器认)。
    //                **长按由 input_thread 自己掐表**,
    //                不走这里:这块接口不报 EV_REP(event2 的 ev bits 里没有 EV_REP),
    //                内核不会生成 value==2 的自动重复,空格那套「第一个 value==2 就是
    //                长按」的判据在这儿根本收不到事件。所以这里只能管短按,而且短按的
    //                Esc 也得等松开、确认没按住超时才能发 —— 见 input_thread。
    //   △(KC_VOLU)→ 短按「回到启动器」,长按重扫程序列表(APP_KEY_REFRESH);加 Ctrl 则
    //                改成开关屏幕背光。都由 input_thread 掐表,这里只负责别让这两颗键
    //                再落进下面那套按字符派发的逻辑(所以下面 KEY_VOLUMEDOWN/UP 两行永远
    //                是死代码,input_thread 里的同名分支先 `continue` 掉了;留着是为了
    //                「这两码归谁管」一目了然)。
    //   ◯/⬠(KC_BRIU/KC_BRID)→ 背光调节浮层。背光是 raw PWM,只有这一条路能调。
    //                加 Ctrl 时这两颗键改调全局音量,那条判断在 input_thread 里(要用
    //                跨节点的 Ctrl 状态),不走这儿 —— 所以这里只管不按 Ctrl 的情况。
    // 键帽符号与这两个坐标的对应是用户 2026-09-23 按实物核对的,反了就把下面四行对调。
    if(code == KEY_VOLUMEDOWN) return 0;
    if(code == KEY_VOLUMEUP) return APP_KEY_BACK_TO_LAUNCHER;
    if(code == KEY_BRIGHTNESSUP) return APP_KEY_BACKLIGHT_UP;
    if(code == KEY_BRIGHTNESSDOWN) return APP_KEY_BACKLIGHT_DOWN;
    // 本机没有 Win 键:Alt+V 打开剪贴板历史(对应 key_codes.h 的 KEY_WIN_V)。
    if(st.alt && code == KEY_V) return APP_KEY_WIN_V;
    if(st.alt && code == KEY_W) return APP_KEY_ALT_W;  // Alt+W:模板日记取天气
    if(st.alt && code == KEY_O) return APP_KEY_TOC;    // Alt+O:大纲目录
    if(st.alt && code == KEY_I) return APP_KEY_ALT_I;  // Alt+I:灵感面板
    if(st.alt && code == KEY_Z) return APP_KEY_ALT_Z;  // Alt+Z:折叠/展开标题
    if(st.ctrl) {
        // Ctrl+@/^ 优先于 Ctrl+数字:美式键位用 Shift+2/6,设备键位 @/^ 占 KEY_LEFTBRACE/KEY_EQUAL
        if((code == KEY_2 && st.shift) || code == KEY_LEFTBRACE) return APP_KEY_INLINE_CODE;
        if((code == KEY_6 && st.shift) || code == KEY_EQUAL) return APP_KEY_STRIKE;
        if(code >= KEY_1 && code <= KEY_6) return APP_KEY_HEADING_BASE + (code - KEY_1);
        if(code == KEY_HOME) return APP_KEY_PAGE_UP;
        if(code == KEY_END) return APP_KEY_PAGE_DOWN;
        if(code == KEY_SPACE) return APP_KEY_IME_TOGGLE;
        if(code == KEY_0) return APP_KEY_ORDERED_LIST;
        if(code == KEY_ENTER) return APP_KEY_CTRL_ENTER;
        if(code == KEY_I) return APP_KEY_CTRL_I;
        if(code == KEY_J) return APP_KEY_CTRL_J;  // 撞 Enter 的 0x0A,给专用码
        if(code == KEY_H) return APP_KEY_CTRL_H;  // 撞退格的 0x08,给专用码
        if(code == KEY_M) return APP_KEY_MD_TOGGLE;  // Ctrl+M:开关 Markdown 渲染
        if(code == KEY_SLASH) return APP_KEY_SEARCH;
        if(code == KEY_MINUS) return APP_KEY_UNORDERED_LIST;
        // menu 键(KEY_LEFTMETA)已不再译成 PageUp;PageUp 改成 Ctrl+PageDown。
        if(code == KEY_PAGEDOWN) return APP_KEY_PAGE_UP;
        if(code == KEY_F) return st.shift ? APP_KEY_TRAD_TOGGLE : 0x06;
        if(code == KEY_Z) return st.shift ? APP_KEY_REDO : 0x1A;
        if(code == KEY_QUESTION || (st.shift && code == KEY_SLASH)) return APP_KEY_HELP;
        int c = letter_of(code);
        if(c) return c - 'a' + 1;
    }
    // F1-F10 直接对应快捷编辑的 10 个文件(F1→1.txt … F9→9.txt,F10→0.txt)。控制台模式下
    // 真键盘的 F 键由 tty 送出字符串序列(见 parse_csi_key),这里覆盖 PJOURNAL_INPUT 那条纯 evdev 路。
    if(!st.ctrl && !st.alt && code >= KEY_F1 && code <= KEY_F10)
        return APP_KEY_FILE_BASE + fkey_file_slot(code - KEY_F1 + 1);
    if(!st.ctrl && !st.alt && code == KEY_F11) return APP_KEY_F11;
    switch(code) {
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
    case KEY_SPACE: return st.shift ? APP_KEY_FULLWIDTH_TOGGLE : ' ';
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

static void dispatch_key_async(void *p) {
    int key = (int)(intptr_t)p;
    app_ui_handle_key(key);
}

// 输入线程 → 主循环的唤醒通道。主循环平时睡到下一个 LVGL timer 或最长轮询
// 间隔,按键排队后写一下 eventfd 让它立刻醒来跑 lv_timer_handler。
static int g_wake_fd = -1;
static std::once_flag g_wake_once;

static int wake_fd() {
    std::call_once(g_wake_once, [] {
        const int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if(fd >= 0) g_wake_fd = fd;
    });
    return g_wake_fd;
}

static void wake_main() {
    const int fd = wake_fd();
    if(fd < 0) return;
    const uint64_t one = 1;
    // EAGAIN:计数还没被消费,已经够唤醒一次,不用再写。
    ssize_t w = write(fd, &one, sizeof one);
    (void)w;
}

static void dispatch_key(int key) {
    if(!key) return;
    // 这里跑在输入线程上,而 lv_async_call → lv_timer_create → lv_ll_ins_head 是往
    // lv_timer_handler 正在遍历的那条定时器链表里**无锁插节点**(lv_timer_handler 全程
    // 握着 lv_lock)。控制台模式下最多 18 条输入线程同时按,链表被改坏的几率很高,
    // 表现为 lv_timer_handler 里遍历走不出来 —— 界面冻死、进程还活着。
    // 必须和 lv_timer_handler 用同一把锁。
    lv_lock();
    lv_async_call(dispatch_key_async, (void *)(intptr_t)key);
    lv_unlock();
    wake_main();
}

void linux_input_wait(int timeout_ms) {
    const int fd = wake_fd();
    if(fd < 0) {
        if(timeout_ms > 0) usleep((useconds_t)timeout_ms * 1000);
        return;
    }
    struct pollfd p {};
    p.fd = fd;
    p.events = POLLIN;
    const int pr = poll(&p, 1, timeout_ms);
    if(pr > 0) {
        uint64_t v;
        while(read(fd, &v, sizeof v) > 0) {}
    }
}

// 长按转符号要「先退格抹掉按下时打出去的那个字符,再打符号」,两步得按顺序落到位。
// 不能拆成两次 dispatch_key:lv_async_call 建出来的定时器周期都是 0,而 lv_timer_create
// 是 lv_ll_ins_head 插到链表最前面 —— 同周期的定时器**后建的先跑**。拆成两次发出去
// 顺序正好反了,变成先打符号再退格,把刚打出来的符号又删掉(屏幕上就是那个字符的
// 长按和普通按下没区别)。合成一个回调里依次调,顺序才是确定的。
static void dispatch_hold_symbol_async(void *p) {
    int sym = (int)(intptr_t)p;
    app_ui_handle_key(8);
    app_ui_handle_key(sym);
}

static void dispatch_hold_symbol(int sym) {
    if(!sym) return;
    lv_lock();
    lv_async_call(dispatch_hold_symbol_async, (void *)(intptr_t)sym);
    lv_unlock();
    wake_main();
}

// 空格长按推说。退格和开录都放到 app_ui 那侧做:那儿才知道当前是不是在编辑器里,
// 不在编辑器就整个不动,免得退格删掉别的东西(同 dispatch_hold_symbol_async 的
// 一个回调里连着调,顺序才是对的)。
static void dispatch_voice_start_async(void *) { app_ui_voice_hold_begin(); }

static void dispatch_voice_start() {
    lv_lock();
    lv_async_call(dispatch_voice_start_async, nullptr);
    lv_unlock();
    wake_main();
}

static void dispatch_voice_end_async(void *) { app_ui_voice_hold_end(); }

static void dispatch_voice_end() {
    lv_lock();
    lv_async_call(dispatch_voice_end_async, nullptr);
    lv_unlock();
    wake_main();
}

static bool read_byte(int fd, uint8_t &ch) {
    ssize_t n = read(fd, &ch, 1);
    return n == 1;
}

static int parse_csi_key(const std::string &seq) {
    if(seq == "[A") return APP_KEY_UP;
    if(seq == "[B") return APP_KEY_DOWN;
    if(seq == "[C") return APP_KEY_RIGHT;
    if(seq == "[D") return APP_KEY_LEFT;
    if(seq == "[H" || seq == "[1~") return APP_KEY_HOME;
    if(seq == "[F" || seq == "[4~") return APP_KEY_END;
    if(seq == "[5~") return APP_KEY_PAGE_UP;
    // Ctrl+PageDown = PageUp。设备键表把这一组合直译成 0xA0(见 dm200_console.map),
    // 这里覆盖外接键盘:tty 仍然只发 [6~,按住 Ctrl 的原始事件由修饰键线程记录。
    if(seq == "[6~") return g_ctrl_held.load() ? APP_KEY_PAGE_UP : APP_KEY_PAGE_DOWN;
    // 控制台键表里 Home/End 的 ctrl 组合是空的(见 dumpkeys 的 keycode 102/107),
    // 正常收不到这种序列;留着是防某些键表给 Ctrl+Home/End 单发带修饰的序列。
    if(seq == "[1;5H" || seq == "[1;5~") return APP_KEY_PAGE_UP;
    if(seq == "[1;5F" || seq == "[4;5~") return APP_KEY_PAGE_DOWN;
    if(seq == "[3~") return 127;
    if(seq == "[1;2A") return APP_KEY_SHIFT_UP;
    if(seq == "[1;2B") return APP_KEY_SHIFT_DOWN;
    if(seq == "[1;2C") return APP_KEY_SHIFT_RIGHT;
    if(seq == "[1;2D") return APP_KEY_SHIFT_LEFT;
    // F 键:keymap 把 F1-F5 定成 \033[[A..\033[[E,F6-F10 定成 \033[17~..\033[21~。
    // 不认的话会掉进下面的 fallback 变成裸 Esc(在主页上等于打开设置)。
    if(seq.size() == 3 && seq[0] == '[' && seq[1] == '[' && seq[2] >= 'A' && seq[2] <= 'E') {
        int slot = seq[2] - 'A' + 1;
        return APP_KEY_FILE_BASE + fkey_file_slot(slot);
    }
    if(seq == "[23~") return APP_KEY_F11;
    if(seq.size() >= 3 && seq[0] == '[' && seq.back() == '~') {
        int n = atoi(seq.c_str() + 1);
        if(n >= 17 && n <= 21)
            return APP_KEY_FILE_BASE + fkey_file_slot(n - 17 + 6);
    }
    // 顶排 ✕:键表里 keycode 114 = F14,字符串 \033[26~;它旁边的静音键 kc 113 = F13 是
    // \033[25~。上面没一条认得它们,会掉进 fallback 变成裸 Esc。可这两颗 Consumer 键的
    // 真身是交给 evdev 那一路的(见 map_key 的 KEY_VOLUMEDOWN 和 input_thread 的掐表),
    // tty 这一路再补一个 Esc,同一次按键就派发两次 —— 浏览页连退两级、浮层上按一下连关
    // 两层。这里明确吞掉(-1 表示「别派发」,和 0 的「不认识,按 Esc 兜底」是两回事)。
    // △(kc 115 = Help)在 func_table 里没有字符串,tty 一个字节都不吐;◯/⬠(kc 224/225)
    // 压根没绑键,都到不了这儿。
    if(seq == "[25~" || seq == "[26~") return -1;
    return 0;
}

static int open_console_input_fd() {
    int fd = open("/dev/tty", O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if(fd >= 0) {
        int mode = 0;
        if(ioctl(fd, KDGETMODE, &mode) == 0) return fd;
        close(fd);
    }
    // 没有控制终端时(SSH 里起、systemd 服务),/dev/tty 是别的 pty,KDGETMODE 不认。
    // 这时要读的是「活动 VT」那个队列,不是写死的 tty1:图形模式设在哪台 VT 上,
    // 内核键盘驱动就把键送进哪台的队列。读错台就是屏幕在 tty7、键进 tty7、应用却
    // 盯着 tty1,按下去毫无反应。
    fd = open(linux_console_active_tty().c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if(fd >= 0) {
        int mode = 0;
        if(ioctl(fd, KDGETMODE, &mode) == 0) return fd;
        close(fd);
    }
    return -1;
}

static void console_input_thread() {
    int fd = open_console_input_fd();
    if(fd < 0) return;

    // 上一个 app 霸着 VT 的时候,内核键盘驱动照样把字符键喂进这条 tty 的输入队列,而
    // 那个 app 未必读它(lvglterm 只读 evdev)。这些字节就一直积着,直到本进程接手才被
    // 读走,看着就像用户刚按的键 —— 最典型的是终端会话里敲过的回车,一回到启动器就把
    // 光标上那个 app 又启动一遍(selection 恰好还是「上次那个」)。开始读之前先丢干净。
    tcflush(fd, TCIFLUSH);

    // 长按转符号:被盯上的那个键吐出来的字节先压 HOLD_DEFER_MS 毫秒再放,压着的这段
    // 时间足够键盘那一路(见 console_modifier_thread)判完这是敲一下还是按住不放;
    // 放的时候再看一眼结论,判成长按就把这个字节丢掉(按下时已经打出去的那一个由
    // 键盘那一路补一个退格抹掉)。
    int held_byte = -1;
    long long held_until = 0;
    auto flush_held = [&]() {
        if(held_byte < 0) return;
        const uint8_t b = (uint8_t)held_byte;
        held_byte = -1;
        if(g_hold_fired.load()) return;
        if(!console_byte_swallowed(b)) dispatch_key(b);
    };

    while(true) {
        if(held_byte >= 0 && now_ms() >= held_until) flush_held();

        uint8_t ch = 0;
        ssize_t n = read(fd, &ch, 1);
        if(n != 1) {
            // 没有按键时阻塞等,别 5ms 空转:空闲时这就是每秒 200 次唤醒。
            // 有被长按判定压着的字节时按剩余时间醒,别误了它。
            struct pollfd p {};
            p.fd = fd;
            p.events = POLLIN;
            int timeout = -1;
            if(held_byte >= 0) {
                long long rem = held_until - now_ms();
                timeout = rem <= 0 ? 0 : (rem > 50 ? 50 : (int)rem);
            }
            if(poll(&p, 1, timeout) < 0) {
                if(errno != EINTR) usleep(100000);
            } else if(p.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                usleep(100000);
            }
            continue;
        }
        // 新字节来了,压着的那个先按原来的次序放出去
        flush_held();

        if(ch == 0) {
            // Ctrl+@ 与 Ctrl+Space 在 tty 里都是 0x00,这里分不出来;
            // 由 console_modifier_thread 按实际键位补发,这边的重复字节丢掉。
            if(g_ctrl_held.load()) continue;
            dispatch_key(APP_KEY_IME_TOGGLE);
            continue;
        }
        if(ch == 0x1e) {
            dispatch_key(APP_KEY_STRIKE);  // Ctrl+^
            continue;
        }
        if(ch == 0x7f) {
            dispatch_key(8);
            continue;
        }
        if(ch != 0x1b) {
            const int watch = g_hold_char.load();
            if(watch && lower_byte(ch) == watch) {
                held_byte = ch;
                held_until = now_ms() + HOLD_DEFER_MS;
                continue;
            }
            if(!console_byte_swallowed(ch)) dispatch_key(ch);
            continue;
        }
        if(g_ctrl_held.load()) {
            // Ctrl+3 在键表里也是 ESC;等修饰键线程确认原始键码。
            for(int i = 0; i < 10 && g_ctrl_last_key.load() == 0; ++i) usleep(1000);
            if(g_ctrl_last_key.load() == KEY_3) continue;
        }

        std::string seq;
        for(int i = 0; i < 8; ++i) {
            usleep(1000);
            uint8_t next = 0;
            if(!read_byte(fd, next)) break;
            seq.push_back((char)next);
            if((next >= 'A' && next <= 'Z') || next == '~') break;
        }
        int key = parse_csi_key(seq);
        // Alt+W/Alt+V/Alt+O 在 tty 里是 ESC 'w'/'v'/'o';console_modifier_thread 已经补发了专用码,
        // 这里别再当成裸 Esc 派发出去。
        if(seq.size() == 1 &&
           (seq[0] == 'v' || seq[0] == 'V' || seq[0] == 'w' || seq[0] == 'W' ||
            seq[0] == 'o' || seq[0] == 'O') &&
           (g_alt_held.load() || g_gui_held.load()))
            continue;
        // Alt+I 同理(ESC 'i');真正的 KEY_ALT_I 由修饰键线程补发
        if(seq.size() == 1 && (seq[0] == 'i' || seq[0] == 'I') &&
           (g_alt_held.load() || g_gui_held.load()))
            continue;
        // Alt+Z 同理(ESC 'z');真正的 KEY_ALT_Z 由修饰键线程补发
        if(seq.size() == 1 && (seq[0] == 'z' || seq[0] == 'Z') &&
           (g_alt_held.load() || g_gui_held.load()))
            continue;
        if(key < 0) continue;   // 明确要求吞掉的序列(顶排 ✕ 在 evdev 那一路已经派发过)
        // 按住 Ctrl 时的 Home/End,PageUp/PageDown 由 console_modifier_thread 直接从
        // evdev 补发(控制台键表里根本没绑这个组合),键表照样会吐出 Home/End 的序列,
        // 这里必须吞掉,不然光标会先跳一下再翻页。
        if(g_ctrl_held.load() && (key == APP_KEY_HOME || key == APP_KEY_END)) continue;
        dispatch_key(key ? key : 27);
    }
}

// app 起来时把存档的音量写回硬件,只做一次。放这儿是因为这块逻辑本来就是共用的:
// 每个 app 都会调 linux_input_start_console() 或 linux_input_start(),而 extra inputs
// 那条路会重复调后者,所以用 once_flag 兜住。见 linux_volume.h 里为什么要重写。
static void volume_boot_once() {
    static std::once_flag flag;
    std::call_once(flag, [] { volume_apply_saved(); });
}

bool linux_input_start_console() {
    int fd = open_console_input_fd();
    if(fd < 0) return false;
    close(fd);
    volume_boot_once();
    std::thread(console_input_thread).detach();
    return true;
}

// 顶排 ✕(KC_VOLD / 114)长按发 APP_KEY_POWER(电源菜单只有启动器认),短按仍是「返回」;
// △(KC_VOLU / 115)长按重扫
// 程序列表(只有启动器认 APP_KEY_REFRESH),短按仍是「回到启动器」。这两颗键都落在这块
// Consumer Control 接口上,而它**不报 EV_REP**(ev bits 里没有),内核一个 value==2 的
// 自动重复都不会发,所以判长按只能自己掐表:read 换成带超时的 poll,按住超过
// POWER_HOLD_MS 就当长按。按下那一刻不能立刻发东西 —— 到底是短按还是长按要等时间到
// 或者松手才知道,所以短按那一下推迟到松开时才补发。
//
// △ 再加 Ctrl 就是「开关屏幕背光」(写 0 真灭 / 恢复原档,见 backlight.h)。这一条和
// Ctrl+◯/⬠ 调音量一样是就地改硬件、不惊动界面 —— 共用输入层做了,启动器、日记、GTD、
// 浮墨、天气、AI 聊天、文件管理器一个 app 都不用改。
static constexpr long long POWER_HOLD_MS = 500;

static void input_thread(std::string device) {
    int fd = open(device.c_str(), O_RDONLY | O_CLOEXEC);
    if(fd < 0) return;
    InputState st;
    bool vold_down = false;
    bool vold_fired = false;
    long long vold_at = 0;
    bool volup_down = false;
    bool volup_fired = false;
    // 按下那一刻 Ctrl 有没有按住。Ctrl 和 △ 分属两个输入节点(event0 / event2),这条线程
    // 里的 st.ctrl 靠不住,得看共用输入层记的全局标志 —— 和 Ctrl+◯/⬠ 调音量同一条判据
    // (见下面那段)。按下时定下来,免得按住的过程中又松 Ctrl 把判断搞乱。
    bool volup_ctrl = false;
    long long volup_at = 0;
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
        // 每次醒来都查一遍计时,不能只在下面 pr==0(超时)那支里查:只要有别的流量把
        // poll 一直唤醒,超时那支就永远轮不到。这台真机的 Consumer Control 接口不发
        // 自动重复,超时是唯一的唤醒源,所以两种写法等价;但 uinput 造的测试设备(以及
        // 任何开着 EV_REP 的设备)会按 ~33ms 连发 value==2,那就只能靠这里兜住。
        if(vold_down && !vold_fired && now_ms() - vold_at >= POWER_HOLD_MS) {
            vold_fired = true;
            dispatch_key(APP_KEY_POWER);
        }
        // Ctrl 按着的时候不认长按:含 Ctrl 的 △ 一律等松手走开关背光,不弹重扫。
        if(volup_down && !volup_fired && !volup_ctrl && now_ms() - volup_at >= POWER_HOLD_MS) {
            volup_fired = true;
            dispatch_key(APP_KEY_REFRESH);
        }
        if(pr == 0) continue;
        if(pf.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
        // 读失败就直接收摊,别 continue:老代码是 while(read(...)==sizeof(ev)),
        // 非 event 设备的 fd(比如误传了个目录)读一下就走。这里若继续转圈,poll 会
        // 一直报可读,变成空转烧 CPU。
        const ssize_t n = read(fd, &ev, sizeof(ev));
        if(n != (ssize_t)sizeof(ev)) {
            if(n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            break;
        }
        if(ev.type != EV_KEY) continue;
        bool down = ev.value != 0;
        // 熄屏状态下,顶排四个方块键先当「唤醒」用:按下那一下把背光点亮,这四码的
        // 其余事件(重复 / 松手)一并吞掉,不触发它原本的动作(Esc / 回启动器 / 背光
        // 浮层)。判据只看 backlight_is_off(),也就是 backlight_toggle_power() 关掉的
        // 那种黑屏(启动器电源菜单里的「关屏」,以及 Ctrl+△)—— 各 app 自己掐的闲置
        // 熄屏(阅读器那套)有各自的唤醒口,不在这儿。
        // 这段必须排在这四个键各自的处理之前:长按也要拦住,否则熄屏时按住 ✕ 过
        // 500ms 照样会弹出电源菜单。
        if(backlight_is_off() &&
           (ev.code == KEY_VOLUMEDOWN || ev.code == KEY_VOLUMEUP ||
            ev.code == KEY_BRIGHTNESSUP || ev.code == KEY_BRIGHTNESSDOWN)) {
            if(ev.value == 1) backlight_toggle_power();
            vold_down = false;
            volup_down = false;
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
        if(ev.code == KEY_VOLUMEUP) {
            if(ev.value == 0) {
                // 加 Ctrl = 开关屏幕背光;不加还是「回到启动器」。背光在共用输入层就地
                // 改掉(写 0 真灭 / 恢复原档),不 dispatch —— 甩黑屏和亮回来本身就是反馈,
                // 各 app 一行都不用改。
                if(volup_down && !volup_fired) {
                    if(volup_ctrl) backlight_toggle_power();
                    else dispatch_key(APP_KEY_BACK_TO_LAUNCHER);
                }
                volup_down = false;
            } else if(ev.value == 1) {
                volup_down = true;
                volup_fired = false;
                volup_ctrl = st.ctrl || g_ctrl_held.load();
                volup_at = now_ms();
            }
            continue;
        }
        if(ev.code == KEY_LEFTSHIFT) {
            if(down) {
                st.left_shift_down = true;
                st.left_shift_used = false;
                st.shift = true;
                if(st.ctrl_tap.code) st.ctrl_tap.used = true;
                if(st.alt_tap.code) st.alt_tap.used = true;
                if(st.gui_tap.code) st.gui_tap.used = true;
            } else {
                if(st.left_shift_down && !st.left_shift_used) dispatch_key(APP_KEY_LSHIFT_TAP);
                st.left_shift_down = false;
                st.shift = false;
            }
            continue;
        }
        if(ev.code == KEY_RIGHTSHIFT) {
            if(down) {
                if(st.ctrl_tap.code) st.ctrl_tap.used = true;
                if(st.alt_tap.code) st.alt_tap.used = true;
                if(st.gui_tap.code) st.gui_tap.used = true;
            }
            st.shift = down;
            continue;
        }
        if(ev.code == KEY_LEFTCTRL || ev.code == KEY_RIGHTCTRL) {
            st.ctrl = down;
            handle_tap_modifier(st.ctrl_tap, ev.code, down);
            if(down) {
                if(st.alt_tap.code) st.alt_tap.used = true;
                if(st.gui_tap.code) st.gui_tap.used = true;
                if(st.shift) st.ctrl_tap.used = true;
            }
            continue;
        }
        if(ev.code == KEY_LEFTALT || ev.code == KEY_RIGHTALT) {
            st.alt = down;
            handle_tap_modifier(st.alt_tap, ev.code, down);
            if(down) {
                if(st.ctrl_tap.code) st.ctrl_tap.used = true;
                if(st.gui_tap.code) st.gui_tap.used = true;
                if(st.shift || st.ctrl) st.alt_tap.used = true;
            }
            continue;
        }
        if(ev.code == KEY_LEFTMETA || ev.code == KEY_RIGHTMETA) {
            handle_tap_modifier(st.gui_tap, ev.code, down);
            if(down) {
                if(st.ctrl_tap.code) st.ctrl_tap.used = true;
                if(st.alt_tap.code) st.alt_tap.used = true;
                if(st.shift || st.ctrl || st.alt) st.gui_tap.used = true;
            }
            continue;
        }
        if(!down) continue;
        if(st.left_shift_down) st.left_shift_used = true;
        if(st.ctrl_tap.code) st.ctrl_tap.used = true;
        if(st.alt_tap.code) st.alt_tap.used = true;
        if(st.gui_tap.code) st.gui_tap.used = true;
        // 组合键开关类的重复事件(value==2,按住不放)不要连发,否则剪贴板/快捷菜单/
        // 大纲目录会被反复开/关,Markdown 渲染会被连续翻转。只放行第一次按下。
        if(ev.value == 2 && st.alt &&
           (ev.code == KEY_V || ev.code == KEY_W || ev.code == KEY_O)) continue;
        if(ev.value == 2 && st.alt && (ev.code == KEY_I || ev.code == KEY_Z)) continue;
        if(ev.value == 2 && st.ctrl && ev.code == KEY_M) continue;
        if(ev.value == 2 && st.ctrl &&
           ((ev.code >= KEY_1 && ev.code <= KEY_6) || ev.code == KEY_0 ||
            ev.code == KEY_MINUS || ev.code == KEY_LEFTBRACE || ev.code == KEY_EQUAL))
            continue;
        if(!st.ctrl && !st.alt && ev.code == KEY_Q && app_ui_is_main_screen()) {
            app_ui_request_quit();
            continue;
        }
        // Ctrl+◯/⬠ = 全局音量(写 UAC 的 Feature Unit,见 linux_volume.h)。音量就地改掉,
        // 不指望各 app 自己处理 —— 这块逻辑在共用输入层,所以启动器、pjournal、GTD、flomo
        // 一个都不改也能调;补发 APP_KEY_VOLUME_* 只是让认这个键的界面亮个百分比浮层。
        //
        // 修饰键不能看 st.ctrl:Ctrl 在键盘(控制台模式下走 event0,由
        // console_modifier_thread 记进 g_ctrl_held),◯/⬠ 在 Consumer Control(event2),
        // 两个节点各有一个 input_thread、各有各的 InputState —— 读 event2 的这条线程里
        // st.ctrl 永远是 false。纯 PJOURNAL_INPUT 那条路(测试用)反过来,只有 st.ctrl 有效。
        if((ev.code == KEY_BRIGHTNESSUP || ev.code == KEY_BRIGHTNESSDOWN) &&
           (st.ctrl || g_ctrl_held.load())) {
            volume_step(ev.code == KEY_BRIGHTNESSUP ? 1 : -1);
            dispatch_key(ev.code == KEY_BRIGHTNESSUP ? APP_KEY_VOLUME_UP : APP_KEY_VOLUME_DOWN);
            continue;
        }
        int key = map_key(ev.code, st);
        dispatch_key(key);
    }
    close(fd);
}

bool linux_input_start(const std::string &device) {
    volume_boot_once();
    std::thread(input_thread, device).detach();
    return true;
}

// 控制台模式下普通按键由 tty 负责(它连键表翻译一起送来了),这里只补 tty 表达不出来
// 的那几个组合键,以及单独的左 Shift 轻点。非键盘设备不含这些键位,读了也不会动作。
static void console_modifier_thread(std::string device) {
    int fd = open(device.c_str(), O_RDONLY | O_CLOEXEC);
    if(fd < 0) return;
    g_modifier_tap_live = true;
    bool left_down = false;
    bool used = false;
    // Ctrl+Shift 轻点切输入法方案。combo_used 记的是「这一对按住期间按过第三个键」,
    // 有的话就是 Ctrl+Shift+F/Z// 那类组合,不能再当成轻点。
    bool combo_used = false;
    TapState ctrl_tap, alt_tap, gui_tap;
    // 长按转符号:hold_code 是正在被盯着的那颗键,hold_fired 记它已经被判成长按。
    int hold_code = 0;
    bool hold_fired = false;
    // 空格长按推说:这一轮空格是不是已经当成「开始听写」发出去了(松手时要配对收尾)
    bool hold_voice = false;
    input_event ev {};
    while(read(fd, &ev, sizeof(ev)) == sizeof(ev)) {
        if(ev.type != EV_KEY) continue;
        bool down = ev.value != 0;
        if(ev.code == KEY_LEFTSHIFT || ev.code == KEY_RIGHTSHIFT) {
            if(ev.code == KEY_LEFTSHIFT) {
                if(down) {
                    left_down = true;
                    used = false;
                } else {
                    if(left_down && !used) {
                        if(g_ctrl_held.load()) {
                            if(!combo_used) {
                                dispatch_key(APP_KEY_IM_SWITCH);
                                ctrl_tap.used = true;
                            }
                        } else {
                            dispatch_key(APP_KEY_LSHIFT_TAP);
                        }
                    }
                    left_down = false;
                }
            }
            if(down) {
                // Shift 加入组合时,别的修饰键就不是"单击"了
                if(ctrl_tap.code) ctrl_tap.used = true;
                if(alt_tap.code) alt_tap.used = true;
                if(gui_tap.code) gui_tap.used = true;
                if(g_ctrl_held.load()) combo_used = false;
            }
            g_shift_held = down;
            continue;
        }
        if(ev.code == KEY_LEFTCTRL || ev.code == KEY_RIGHTCTRL) {
            if(down) {
                if(g_shift_held.load()) combo_used = false;
                g_ctrl_held = true;
                ctrl_tap.code = ev.code;
                ctrl_tap.used = g_shift_held.load() || alt_tap.code != 0 || gui_tap.code != 0;
            } else {
                // 先松 Ctrl 也算轻点,但要把 used 立起来,免得随后松 Shift 又发一次
                if(g_shift_held.load() && !combo_used) {
                    dispatch_key(APP_KEY_IM_SWITCH);
                    used = true;
                    ctrl_tap.used = true;
                }
                g_ctrl_held = false;
                g_ctrl_last_key = 0;
                handle_tap_modifier(ctrl_tap, ev.code, false);
            }
            continue;
        }
        if(ev.code == KEY_LEFTALT || ev.code == KEY_RIGHTALT) {
            if(down) {
                g_alt_held = true;
                alt_tap.code = ev.code;
                alt_tap.used = g_shift_held.load() || g_ctrl_held.load() || gui_tap.code != 0;
            } else {
                g_alt_held = false;
                handle_tap_modifier(alt_tap, ev.code, false);
            }
            continue;
        }
        if(ev.code == KEY_LEFTMETA || ev.code == KEY_RIGHTMETA) {
            if(down) {
                g_gui_held = true;
                gui_tap.code = ev.code;
                gui_tap.used = g_shift_held.load() || g_ctrl_held.load() || alt_tap.code != 0;
            } else {
                g_gui_held = false;
                handle_tap_modifier(gui_tap, ev.code, false);
            }
            continue;
        }
        // 长按转符号:控制台那一路看不到按下/松开,只能由这里判定 —— 键一直按着,
        // 内核就会开始自动重复(实测 250ms 后开始、约 40ms 一次),所以第一个重复
        // 事件(value==2)就是「这是长按」的信号。判定和发送都在这里做,但按下时
        // 打出去的那个字符是 tty 那一侧发的,只能补一个退格抹掉;这个键后面连发的
        // 字节由 tty 那一侧丢掉(见 console_input_thread)。
        const int hold_sym = long_press_symbol(ev.code);
        if(hold_sym) {
            if(ev.value == 0) {
                if(hold_code == ev.code) {
                    hold_code = 0;
                    hold_fired = false;
                    // 只收掉「盯着谁」,不动 g_hold_fired:tty 那边可能正压着最后那个
                    // 重复字节等结论,这时候清了旗子它就会当成普通字符放出去(按下时
                    // 已经打出来的那个字符才刚被退格抹掉)。旗子留到下一次按下时再清。
                    g_hold_char.store(0);
                }
            } else if(!g_ctrl_held.load()) {
                if(ev.value == 1) {
                    hold_code = ev.code;
                    hold_fired = false;
                    g_hold_char.store(letter_of(ev.code));
                    g_hold_fired.store(false);
                } else if(ev.value == 2 && hold_code == ev.code && !hold_fired) {
                    hold_fired = true;
                    // 旗子要抢在 dispatch_hold_symbol 前面立:tty 那边正压着这个字节
                    // 等结论,而 dispatch_hold_symbol 要拿 lv_lock,万一渲染正占着会卡
                    // 上一会儿。
                    g_hold_fired.store(true);
                    dispatch_hold_symbol(hold_sym);
                }
            }
        }
        // 空格长按推说:判定和长按转符号完全一样(第一个自动重复事件就是「长按」),
        // 只是动作换成「开录 / 停录」。按下时 tty 已经打进编辑器的那个空格由 app_ui
        // 那侧退格抹掉,不在编辑器里则整个不动 —— 所以这儿只管派发,不碰编辑器。
        // Ctrl+Space 走 tty 的 0x00(输入法开关)、Shift+Space 是全角开关(下面那段),
        // 两种都得放过。
        if(ev.code == KEY_SPACE) {
            if(ev.value == 0) {
                if(hold_code == KEY_SPACE) {
                    hold_code = 0;
                    hold_fired = false;
                    // 同符号那一路:只收「盯着谁」,g_hold_fired 留到下次按下再清
                    g_hold_char.store(0);
                    if(hold_voice) {
                        hold_voice = false;
                        dispatch_voice_end();
                    }
                }
            } else if(!g_ctrl_held.load() && !g_shift_held.load()) {
                if(ev.value == 1) {
                    hold_code = KEY_SPACE;
                    hold_fired = false;
                    hold_voice = false;
                    g_hold_char.store(' ');
                    g_hold_fired.store(false);
                } else if(ev.value == 2 && hold_code == KEY_SPACE && !hold_fired) {
                    hold_fired = true;
                    hold_voice = true;
                    // 抢在 dispatch 前面立,理由同上面符号那段
                    g_hold_fired.store(true);
                    dispatch_voice_start();
                }
            }
        }
        if(!down) continue;
        if(g_ctrl_held.load()) g_ctrl_last_key = ev.code;
        if(left_down) used = true;
        if(ctrl_tap.code) ctrl_tap.used = true;
        if(alt_tap.code) alt_tap.used = true;
        if(gui_tap.code) gui_tap.used = true;
        if(g_ctrl_held.load() && g_shift_held.load()) combo_used = true;
        if(g_ctrl_held && g_shift_held) {
            if(ev.code == KEY_F) dispatch_key(APP_KEY_TRAD_TOGGLE);
            else if(ev.code == KEY_Z) dispatch_key(APP_KEY_REDO);
            else if(ev.code == KEY_SLASH || ev.code == KEY_QUESTION) dispatch_key(APP_KEY_HELP);
            continue;
        }
        // Ctrl+Space 走 tty 的 0x00(输入法开关),别在这里抢
        if(g_shift_held && !g_ctrl_held && ev.code == KEY_SPACE)
            dispatch_key(APP_KEY_FULLWIDTH_TOGGLE);
        // Ctrl+Home / Ctrl+End → PageUp / PageDown。控制台键表把 Home/End 映射成
        // Find/Select(\033[1~ / \033[4~),ctrl 组合是空的,一条字节都不吐,只能从
        // evdev 这边补;tty 侧对应的 Home/End 序列由 console_input_thread 在
        // g_ctrl_held 时吞掉,不会重复。
        if(g_ctrl_held && (ev.code == KEY_HOME || ev.code == KEY_END))
            dispatch_key(ev.code == KEY_HOME ? APP_KEY_PAGE_UP : APP_KEY_PAGE_DOWN);
        // Alt/GUI+W / Alt/GUI+V:tty 那头只翻译出裸 'w'/'v'(或吞成 Esc 前缀),
        // 这里从 evdev 补发专用码。只认按下,按住不放的重复事件不要连发。
        if(ev.value == 1 && (g_alt_held.load() || g_gui_held.load())) {
            if(ev.code == KEY_V) { dispatch_key(APP_KEY_WIN_V); continue; }
            if(ev.code == KEY_W) { dispatch_key(APP_KEY_ALT_W); continue; }
            if(ev.code == KEY_O) { dispatch_key(APP_KEY_TOC); continue; }
            if(ev.code == KEY_I) { dispatch_key(APP_KEY_ALT_I); continue; }
            if(ev.code == KEY_Z) { dispatch_key(APP_KEY_ALT_Z); continue; }
        }
        // Ctrl+J/Ctrl+H/Ctrl+I/Ctrl+M:tty 那头是 0x0A/0x08/0x09/0x0D(撞回车/退格/Tab),
        // 这里补发专用码。
        if(ev.value == 1 && g_ctrl_held.load() && !g_shift_held.load()) {
            if(ev.code == KEY_J) { dispatch_key(APP_KEY_CTRL_J); continue; }
            if(ev.code == KEY_H) { dispatch_key(APP_KEY_CTRL_H); continue; }
            if(ev.code == KEY_I) { dispatch_key(APP_KEY_CTRL_I); continue; }
            if(ev.code == KEY_M) { dispatch_key(APP_KEY_MD_TOGGLE); continue; }
            if(ev.code == KEY_LEFTBRACE) { dispatch_key(APP_KEY_INLINE_CODE); continue; }
            if(ev.code == KEY_SPACE) { dispatch_key(APP_KEY_IME_TOGGLE); continue; }
            // Ctrl+0 在设备键表里是 0x00;Ctrl+- 没有控制映射,都要补发
            if(ev.code == KEY_0) { dispatch_key(APP_KEY_ORDERED_LIST); continue; }
            if(ev.code == KEY_MINUS) { dispatch_key(APP_KEY_UNORDERED_LIST); continue; }
            // Ctrl+1..6:切当前行标题级别
            if(ev.code >= KEY_1 && ev.code <= KEY_6) {
                dispatch_key(APP_KEY_HEADING_BASE + (ev.code - KEY_1));
                continue;
            }
        }
        if(ev.value == 1 && g_ctrl_held.load() && g_shift_held.load() && ev.code == KEY_2) {
            dispatch_key(APP_KEY_INLINE_CODE);
            continue;
        }
        if(ev.value == 1 && g_ctrl_held.load() && g_shift_held.load() && ev.code == KEY_6) {
            dispatch_key(APP_KEY_STRIKE);
            continue;
        }
        // Ctrl+Enter → 发送/保存。同样只能从 evdev 补:键表里 Ctrl+Enter 就是 K_ENTER,
        // tty 那一路和普通回车一样吐 0x0d(见 console_byte_swallowed),分不出来。
        // 只认按下(value==1):按住不放时这块接口虽然不报自动重复,但 uinput 之类开了
        // EV_REP 的设备会连发 value==2,放到编辑器里就成了连发好几条消息。
        if(g_ctrl_held && ev.code == KEY_ENTER && ev.value == 1)
            dispatch_key(APP_KEY_CTRL_ENTER);
    }
    close(fd);
}

// 键盘未必挂在 event0(枚举顺序会变),所以整个 /dev/input/event* 都开一遍,开不了就算了。
bool linux_input_start_console_modifiers() {
    for(int i = 0; i < 16; ++i) {
        std::string path = "/dev/input/event" + std::to_string(i);
        if(access(path.c_str(), R_OK) == 0)
            std::thread(console_modifier_thread, path).detach();
    }
    return true;
}
