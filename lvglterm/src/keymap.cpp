#include "keymap.h"

#include <linux/input-event-codes.h>

namespace term {

namespace {

// pjournal 的 AppKey(../pjournal-lvgl-typix/include/key_codes.h)。这里是照抄的一份
// 副本,不是 #include —— 那个头里的 KEY_UP / KEY_HOME / KEY_END / KEY_HELP / KEY_POWER
// 都会和 <linux/input-event-codes.h> 的同名宏撞车。宏是文本替换,`return KEY_UP` 会被
// 悄悄换成 evdev 的 103(= 'g'),编译还过。pjournal 自己在 linux_input.cpp 里也是
// 另写一份 APP_KEY_* 绕开这个。**值必须和 key_codes.h 逐字一致** ——
// fcitx5_ime.cpp 的 translate_app_key 认的就是这些数。
//
// 跨文件也用得到的几个(kAppKey*,main.cpp / input.cpp 那边要判)在 keymap.h 里。
// 跨文件也用得到的几个(kAppKey*,main.cpp / input.cpp 那边要判)在 keymap.h 里。
// 方向键那四个也在那边 —— 设置界面要用它们上下左右移。
constexpr int APP_KEY_CTRL_I = 0x8A;
constexpr int APP_KEY_HOME = 0x8E;
constexpr int APP_KEY_END = 0x8F;
constexpr int APP_KEY_PAGE_UP = 0xA0;
constexpr int APP_KEY_PAGE_DOWN = 0xA1;
constexpr int APP_KEY_SEARCH = 0xA2;
constexpr int APP_KEY_REDO = 0xA4;

constexpr int kBigScroll = 1000000;

// 字母键在 input 码里分三段排(Q..P 是 16..25,A..L 是 30..38,Z..M 是 44..50),
// 按 KEY_A 等差推出来的字符是错的,必须查表。
int letter_of(int code) {
    static const char qrow[] = "qwertyuiop";
    static const char arow[] = "asdfghjkl";
    static const char zrow[] = "zxcvbnm";
    if(code >= KEY_Q && code <= KEY_P) return qrow[code - KEY_Q];
    if(code >= KEY_A && code <= KEY_L) return arow[code - KEY_A];
    if(code >= KEY_Z && code <= KEY_M) return zrow[code - KEY_Z];
    return 0;
}

int shifted_digit(int code) {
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

// 不带任何修饰时的字符。带 Shift 就是移位之后的那个。
int plain_char(int code, bool shift) {
    switch(code) {
    case KEY_MINUS: return shift ? '_' : '-';
    case KEY_EQUAL: return shift ? '+' : '=';
    case KEY_LEFTBRACE: return shift ? '{' : '[';
    case KEY_RIGHTBRACE: return shift ? '}' : ']';
    case KEY_BACKSLASH: return shift ? '|' : '\\';
    case KEY_SEMICOLON: return shift ? ':' : ';';
    case KEY_APOSTROPHE: return shift ? '"' : '\'';
    case KEY_GRAVE: return shift ? '~' : '`';
    case KEY_COMMA: return shift ? '<' : ',';
    case KEY_DOT: return shift ? '>' : '.';
    case KEY_SLASH: return shift ? '?' : '/';
    default: break;
    }
    const int ch = letter_of(code);
    if(ch) return shift ? ch - 32 : ch;
    if(code >= KEY_1 && code <= KEY_0) {
        if(shift) {
            const int s = shifted_digit(code);
            if(s) return s;
        }
        // KEY_0 是 11,所以这里正好把 1..9 和 0 都盖住
        return code == KEY_0 ? '0' : '1' + code - KEY_1;
    }
    return 0;
}

// F 键在 evdev 里不连续(F1..F10 是 59..68,F11/F12 跳到 87/88),而且中间那段
// 59..88 里还夹着别的键,所以不能拿 F1 做等差。
int fkey_of(int code) {
    switch(code) {
    case KEY_F1: return kKeyF1;
    case KEY_F2: return kKeyF2;
    case KEY_F3: return kKeyF3;
    case KEY_F4: return kKeyF4;
    case KEY_F5: return kKeyF5;
    case KEY_F6: return kKeyF6;
    case KEY_F7: return kKeyF7;
    case KEY_F8: return kKeyF8;
    case KEY_F9: return kKeyF9;
    case KEY_F10: return kKeyF10;
    case KEY_F11: return kKeyF11;
    case KEY_F12: return kKeyF12;
    default: return 0;
    }
}

}  // namespace

int translate(int code, bool shift, bool ctrl, bool alt) {
    // ---- 顶排四颗 Consumer 键 ----
    //   ✕(KC_VOLU)  → 退出(退出后 runsv 把启动器拉回来,见 Launcher/APPS.md 第 3 节)
    //   △(KC_VOLD)  → Esc。**不做长按判定**:vim 里 Esc 要随手就有。
    //   ◯/⬠         → 背光加减。背光是 raw PWM,只有这条路能调。
    if(code == KEY_VOLUMEUP) return kKeyQuit;
    if(code == KEY_VOLUMEDOWN) return 27;
    if(code == KEY_BRIGHTNESSUP) return kKeyBacklightUp;
    if(code == KEY_BRIGHTNESSDOWN) return kKeyBacklightDown;

    // ---- Ctrl 组合 ----
    if(ctrl) {
        // 空格在终端里只有「Ctrl+Space = NUL」这一个传统用法,用不上;留给输入法开关,
        // 和 pjournal/Launcher 保持一致。
        if(code == KEY_SPACE) return kAppKeyImeToggle;
        // Ctrl+I / Ctrl+M 的字节和 Tab / CR 撞车(都是 0x09 / 0x0d),单独给个码,
        // 这样输入法看到的是「i+Ctrl」「Return+Ctrl」而不是 Tab。
        if(code == KEY_I) return APP_KEY_CTRL_I;
        if(code == KEY_M || code == KEY_ENTER) return kAppKeyCtrlEnter;
        if(code == KEY_F) return shift ? kAppKeyTradToggle : 0x06;  // Ctrl+F / Ctrl+Shift+F
        if(code == KEY_Z) return shift ? APP_KEY_REDO : 0x1a;         // Ctrl+Z / Ctrl+Shift+Z
        if(code == KEY_SLASH || code == KEY_QUESTION) return shift ? kAppKeyHelp : APP_KEY_SEARCH;
        // Ctrl+[ 是 vim 里的 Esc,也是 0x1b。输入法把它当 XK_Escape 处理(取消组字)。
        if(code == KEY_LEFTBRACE) return 27;
        if(code == KEY_BACKSLASH) return 0x1c;
        if(code == KEY_RIGHTBRACE) return 0x1d;
        // Ctrl+1..6 在 pjournal 里是标题快捷键;终端这边按 tty 原本的字节转发。
        if(code == KEY_3) return 0x1b;
        if(code == KEY_4) return 0x1c;
        if(code == KEY_5) return 0x1d;
        if(code == KEY_6) return 0x1f;
        const int c = letter_of(code);
        if(c) return c - 'a' + 1;
        return 0;
    }

    // ---- F 键:不再映射成 pjournal 的文件槽位,老老实实发 VT 序列 ----
    if(const int f = fkey_of(code)) return f;
    if(code == KEY_INSERT) return kKeyInsert;

    // ---- Shift + 方向/翻页 = 翻回看 ----
    if(shift) {
        switch(code) {
        case KEY_UP: return kKeyScrollLineUp;
        case KEY_DOWN: return kKeyScrollLineDown;
        case KEY_PAGEUP: return kKeyScrollPageUp;
        case KEY_PAGEDOWN: return kKeyScrollPageDown;
        case KEY_HOME: return kKeyScrollTop;
        case KEY_END: return kKeyScrollBottom;
        default: break;
        }
    }

    // Shift+空格是全角开关,沿用 pjournal 的键位。输入法没开时 bytes_for() 会把它
    // 退回成一个普通空格,不会是哑键。
    if(code == KEY_SPACE) return shift ? (int)kAppKeyFullwidthToggle : ' ';

    // ---- Alt + 可打印字符 → ESC 前缀(readline 的 meta 键靠这个) ----
    if(alt) {
        const int ch = plain_char(code, shift);
        if(ch > 0) return kKeyAltBase + ch;
    }

    switch(code) {
    case KEY_UP: return kAppKeyUp;
    case KEY_DOWN: return kAppKeyDown;
    case KEY_LEFT: return kAppKeyLeft;
    case KEY_RIGHT: return kAppKeyRight;
    case KEY_HOME: return APP_KEY_HOME;
    case KEY_END: return APP_KEY_END;
    case KEY_PAGEUP: return APP_KEY_PAGE_UP;
    case KEY_PAGEDOWN: return APP_KEY_PAGE_DOWN;
    case KEY_ESC: return 27;
    case KEY_BACKSPACE: return 8;
    case KEY_DELETE: return 127;
    case KEY_ENTER: return '\n';
    case KEY_TAB: return '\t';
    default: break;
    }

    return plain_char(code, shift);
}

std::string bytes_for(int key, bool app_cursor_keys) {
    if(key <= 0) return std::string();

    // 这几个的码位落在字节区间里,但含义和「原样发这个字节」不一样,先挑出来。
    if(key == 8) return std::string(1, '\x7f');  // 终端的 VERASE 是 0x7f,不是 8
    if(key == 127) return "\033[3~";             // Delete
    if(key == '\n') return "\r";                 // Enter 发 CR(pty 那边的 ICRNL 会转成 NL)
    if(key < 0x80) return std::string(1, (char)key);

    if(key >= kKeyAltBase) {
        std::string s = "\033";
        s.push_back((char)(key - kKeyAltBase));
        return s;
    }

    switch(key) {
    case kAppKeyUp: return app_cursor_keys ? "\033OA" : "\033[A";
    case kAppKeyDown: return app_cursor_keys ? "\033OB" : "\033[B";
    case kAppKeyRight: return app_cursor_keys ? "\033OC" : "\033[C";
    case kAppKeyLeft: return app_cursor_keys ? "\033OD" : "\033[D";
    case APP_KEY_HOME: return app_cursor_keys ? "\033OH" : "\033[H";
    case APP_KEY_END: return app_cursor_keys ? "\033OF" : "\033[F";
    case APP_KEY_PAGE_UP: return "\033[5~";
    case APP_KEY_PAGE_DOWN: return "\033[6~";

    case APP_KEY_CTRL_I: return "\t";
    case kAppKeyCtrlEnter: return "\r";

    // 输入法没开(或没组字)的时候 Shift+空格就是个空格,别变成哑键。
    case kAppKeyFullwidthToggle: return " ";
    // Ctrl+/ 在 xterm 里就是 0x1f(readline 的 undo)。
    case APP_KEY_SEARCH: return std::string(1, '\x1f');

    case kKeyF1: return "\033OP";
    case kKeyF2: return "\033OQ";
    case kKeyF3: return "\033OR";
    case kKeyF4: return "\033OS";
    case kKeyF5: return "\033[15~";
    case kKeyF6: return "\033[17~";
    case kKeyF7: return "\033[18~";
    case kKeyF8: return "\033[19~";
    case kKeyF9: return "\033[20~";
    case kKeyF11: return "\033[23~";
    case kKeyF12: return "\033[24~";
    case kKeyInsert: return "\033[2~";

    default: break;
    }
    // F10(菜单)、回看、退出、背光、IME *TOGGLE 这些不进 pty
    return std::string();
}

int hold_symbol(int code) {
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

int base_char(int code) {
    return hold_symbol(code) ? letter_of(code) : 0;
}

int scroll_lines(int key, int rows) {
    switch(key) {
    case kKeyScrollLineUp: return 1;
    case kKeyScrollLineDown: return -1;
    case kKeyScrollPageUp: return rows > 1 ? rows - 1 : 1;
    case kKeyScrollPageDown: return rows > 1 ? -(rows - 1) : -1;
    case kKeyScrollTop: return kBigScroll;
    case kKeyScrollBottom: return -kBigScroll;
    default: return 0;
    }
}

}  // namespace term
