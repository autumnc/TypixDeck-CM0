// 宿主机上的键码翻译测试。只链 src/keymap.cpp,不碰 LVGL/evdev/输入法。
//
//   cmake -S . -B build-host -DLVGLTERM_BUILD_TESTS=ON && cmake --build build-host
//   ./build-host/keymap_test
//
// 这里**故意不 include pjournal 的 key_codes.h**:它的 KEY_UP/KEY_HOME/KEY_HELP 和
// <linux/input-event-codes.h> 的同名宏撞车,测试里会变得没法读。下面用字面量写死
// AppKey 的值 —— 那正是和 fcitx5_ime.cpp 的 translate_app_key 之间的契约。

#include "keymap.h"

#include <cstdio>
#include <string>

#include <linux/input-event-codes.h>

using namespace term;

// pjournal/include/key_codes.h 的值,逐字抄来当契约
enum : int {
    AK_UP = 0x80,
    AK_DOWN = 0x81,
    AK_LEFT = 0x82,
    AK_RIGHT = 0x83,
    AK_IME_TOGGLE = 0x84,
    AK_CTRL_ENTER = 0x85,
    AK_CTRL_I = 0x8A,
    AK_FULLWIDTH_TOGGLE = 0x8B,
    AK_TRAD_TOGGLE = 0x8C,
    AK_HOME = 0x8E,
    AK_END = 0x8F,
    AK_PAGE_UP = 0xA0,
    AK_PAGE_DOWN = 0xA1,
    AK_SEARCH = 0xA2,
    AK_HELP = 0xA3,
    AK_REDO = 0xA4,
};

static int g_pass = 0;
static int g_fail = 0;

static std::string show(const std::string &s) {
    std::string o = "\"";
    for(char c : s) {
        const unsigned char u = (unsigned char)c;
        if(u == 0x1b) o += "\\e";
        else if(u == '\n') o += "\\n";
        else if(u == '\r') o += "\\r";
        else if(u == '\t') o += "\\t";
        else if(u == 0x7f) o += "\\x7f";
        else if(u < 0x20) {
            char b[8];
            std::snprintf(b, sizeof(b), "\\x%02x", u);
            o += b;
        } else {
            o += (char)u;
        }
    }
    o += "\"";
    return o;
}

#define CHECK(cond)                                                        \
    do {                                                                   \
        if(cond) {                                                         \
            ++g_pass;                                                      \
        } else {                                                           \
            ++g_fail;                                                      \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);    \
        }                                                                  \
    } while(0)

#define CHECK_INT(expr, want)                                                     \
    do {                                                                          \
        const long _a = (long)(expr);                                             \
        const long _b = (long)(want);                                             \
        if(_a == _b) {                                                            \
            ++g_pass;                                                             \
        } else {                                                                  \
            ++g_fail;                                                             \
            std::printf("FAIL %s:%d  %s == %s   (got %ld, want %ld)\n",           \
                        __FILE__, __LINE__, #expr, #want, _a, _b);                \
        }                                                                         \
    } while(0)

#define CHECK_STR(expr, want)                                                     \
    do {                                                                          \
        const std::string _a = (expr);                                            \
        const std::string _b = (want);                                            \
        if(_a == _b) {                                                            \
            ++g_pass;                                                             \
        } else {                                                                  \
            ++g_fail;                                                             \
            std::printf("FAIL %s:%d\n  got  %s\n  want %s\n", __FILE__, __LINE__, \
                        show(_a).c_str(), show(_b).c_str());                      \
        }                                                                         \
    } while(0)

static int tr(int code, bool shift = false, bool ctrl = false, bool alt = false) {
    return translate(code, shift, ctrl, alt);
}

// ------------------------------------------------------------ 顶排 Consumer

static void test_consumer_keys() {
    CHECK_INT(tr(KEY_VOLUMEUP), kKeyQuit);        // ✕ 退出
    CHECK_INT(tr(KEY_VOLUMEDOWN), 27);            // △ = Esc
    CHECK_INT(tr(KEY_BRIGHTNESSUP), kKeyBacklightUp);
    CHECK_INT(tr(KEY_BRIGHTNESSDOWN), kKeyBacklightDown);
    // 顶排键不管修饰:按着 Shift 点 ✕ 还是退出。
    CHECK_INT(tr(KEY_VOLUMEUP, true, true, true), kKeyQuit);
}

// ------------------------------------------------------------------ 单字符

static void test_letters() {
    CHECK_INT(tr(KEY_A), 'a');
    CHECK_INT(tr(KEY_Z), 'z');
    CHECK_INT(tr(KEY_Q), 'q');
    CHECK_INT(tr(KEY_P), 'p');
    CHECK_INT(tr(KEY_L), 'l');
    CHECK_INT(tr(KEY_M), 'm');
    CHECK_INT(tr(KEY_N), 'n');
    // 大写
    CHECK_INT(tr(KEY_A, true), 'A');
    CHECK_INT(tr(KEY_M, true), 'M');
    // 字母表里中间那几个不能因为 input 码不连续就串位
    CHECK_INT(tr(KEY_O), 'o');
    CHECK_INT(tr(KEY_S), 's');
    CHECK_INT(tr(KEY_X), 'x');
}

static void test_digits() {
    CHECK_INT(tr(KEY_1), '1');
    CHECK_INT(tr(KEY_9), '9');
    CHECK_INT(tr(KEY_0), '0');            // KEY_0 是 11,别落回 1+11-1='1'
    CHECK_INT(tr(KEY_1, true), '!');
    CHECK_INT(tr(KEY_0, true), ')');
    CHECK_INT(tr(KEY_5, true), '%');
}

static void test_punctuation() {
    CHECK_INT(tr(KEY_MINUS), '-');
    CHECK_INT(tr(KEY_MINUS, true), '_');
    CHECK_INT(tr(KEY_EQUAL), '=');
    CHECK_INT(tr(KEY_EQUAL, true), '+');
    CHECK_INT(tr(KEY_LEFTBRACE), '[');
    CHECK_INT(tr(KEY_LEFTBRACE, true), '{');
    CHECK_INT(tr(KEY_RIGHTBRACE), ']');
    CHECK_INT(tr(KEY_SEMICOLON, true), ':');
    CHECK_INT(tr(KEY_APOSTROPHE, true), '"');
    CHECK_INT(tr(KEY_GRAVE, true), '~');
    CHECK_INT(tr(KEY_COMMA, true), '<');
    CHECK_INT(tr(KEY_DOT, true), '>');
    CHECK_INT(tr(KEY_SLASH, true), '?');
    CHECK_INT(tr(KEY_BACKSLASH), '\\');
    CHECK_INT(tr(KEY_BACKSLASH, true), '|');
    // 没映射的键返回 0(键不管)
    CHECK_INT(tr(KEY_LEFTCTRL), 0);
    CHECK_INT(tr(KEY_LEFTALT), 0);
    CHECK_INT(tr(KEY_CAPSLOCK), 0);
}

static void test_specials() {
    CHECK_INT(tr(KEY_ENTER), '\n');
    CHECK_INT(tr(KEY_TAB), '\t');
    CHECK_INT(tr(KEY_BACKSPACE), 8);
    CHECK_INT(tr(KEY_DELETE), 127);
    CHECK_INT(tr(KEY_ESC), 27);
    CHECK_INT(tr(KEY_SPACE), ' ');
}

static void test_arrows_plain() {
    CHECK_INT(tr(KEY_UP), AK_UP);
    CHECK_INT(tr(KEY_DOWN), AK_DOWN);
    CHECK_INT(tr(KEY_LEFT), AK_LEFT);
    CHECK_INT(tr(KEY_RIGHT), AK_RIGHT);
    CHECK_INT(tr(KEY_HOME), AK_HOME);
    CHECK_INT(tr(KEY_END), AK_END);
    CHECK_INT(tr(KEY_PAGEUP), AK_PAGE_UP);
    CHECK_INT(tr(KEY_PAGEDOWN), AK_PAGE_DOWN);
    // 这些码必须落在 AppKey 段(0x80-0xA9),输入法才认得
    CHECK(AK_UP >= 0x80 && AK_UP < 0x100);
}

// ----------------------------------------------------------- 回看 / 修饰键

static void test_scrollback_keys() {
    CHECK_INT(tr(KEY_UP, true), kKeyScrollLineUp);
    CHECK_INT(tr(KEY_DOWN, true), kKeyScrollLineDown);
    CHECK_INT(tr(KEY_PAGEUP, true), kKeyScrollPageUp);
    CHECK_INT(tr(KEY_PAGEDOWN, true), kKeyScrollPageDown);
    CHECK_INT(tr(KEY_HOME, true), kKeyScrollTop);
    CHECK_INT(tr(KEY_END, true), kKeyScrollBottom);
    // 回看码必须落在 AppKey 之外,否则输入法会把它当方向键吃掉。
    CHECK(kKeyScrollLineUp >= 0x100);
    CHECK(kKeyScrollTop >= 0x100);
}

static void test_ctrl_letters() {
    CHECK_INT(tr(KEY_A, false, true), 0x01);
    CHECK_INT(tr(KEY_C, false, true), 0x03);  // Ctrl+C → SIGINT
    CHECK_INT(tr(KEY_D, false, true), 0x04);
    CHECK_INT(tr(KEY_Z, false, true), 0x1a);
    // Ctrl+I / Ctrl+M 撞 Tab / CR,单独给码让输入法看得懂
    CHECK_INT(tr(KEY_I, false, true), AK_CTRL_I);
    CHECK_INT(tr(KEY_M, false, true), AK_CTRL_ENTER);
    CHECK_INT(tr(KEY_ENTER, false, true), AK_CTRL_ENTER);
    // Ctrl+[ 是 vim 里的 Esc
    CHECK_INT(tr(KEY_LEFTBRACE, false, true), 27);
    CHECK_INT(tr(KEY_BACKSLASH, false, true), 0x1c);
    CHECK_INT(tr(KEY_RIGHTBRACE, false, true), 0x1d);
    CHECK_INT(tr(KEY_SPACE, false, true), AK_IME_TOGGLE);
    // Ctrl+Shift 走另一套
    CHECK_INT(tr(KEY_Z, true, true), AK_REDO);
    CHECK_INT(tr(KEY_F, false, true), 0x06);
    CHECK_INT(tr(KEY_F, true, true), AK_TRAD_TOGGLE);
    CHECK_INT(tr(KEY_SLASH, false, true), AK_SEARCH);
    CHECK_INT(tr(KEY_SLASH, true, true), AK_HELP);
    // Ctrl+1/2 没有定义;Ctrl+3..6 按 tty 原本的字节转发
    CHECK_INT(tr(KEY_1, false, true), 0);
    CHECK_INT(tr(KEY_2, false, true), 0);
    CHECK_INT(tr(KEY_3, false, true), 0x1b);
    CHECK_INT(tr(KEY_4, false, true), 0x1c);
    CHECK_INT(tr(KEY_5, false, true), 0x1d);
    CHECK_INT(tr(KEY_6, false, true), 0x1f);
}

static void test_fullwidth_toggle() {
    CHECK_INT(tr(KEY_SPACE, true), AK_FULLWIDTH_TOGGLE);
    // 输入法没开时 bytes_for 要把它退回成空格,不能是哑键
    CHECK_STR(bytes_for(tr(KEY_SPACE, true), false), " ");
}

static void test_alt() {
    CHECK_INT(tr(KEY_B, false, false, true), kKeyAltBase + 'b');
    CHECK_INT(tr(KEY_B, true, false, true), kKeyAltBase + 'B');
    CHECK_INT(tr(KEY_1, false, false, true), kKeyAltBase + '1');
    // Alt+方向键不成立
    CHECK_INT(tr(KEY_UP, false, false, true), AK_UP);
    // Ctrl 优先于 Alt
    CHECK_INT(tr(KEY_B, false, true, true), 0x02);
}

static void test_fkeys() {
    // F11/F12 在 evdev 里是 87/88,F1..F10 是 59..68 —— 不能拿 F1 等差推
    CHECK_INT(tr(KEY_F1), kKeyF1);
    CHECK_INT(tr(KEY_F10), kKeyF10);
    CHECK_INT(tr(KEY_F11), kKeyF11);
    CHECK_INT(tr(KEY_F12), kKeyF12);
    CHECK_INT(tr(KEY_INSERT), kKeyInsert);
    // 夹在 F10 和 F11 中间的那些键不能被当成 F 键
    CHECK_INT(tr(KEY_KP1), 0);
    CHECK_INT(tr(KEY_LEFTMETA), 0);
    CHECK(kKeyF1 >= 0x100);
    CHECK(kKeyInsert >= 0x100);
}

// --------------------------------------------------------------- bytes_for

static void test_bytes_printable() {
    CHECK_STR(bytes_for('a', false), "a");
    CHECK_STR(bytes_for(' ', false), " ");
    CHECK_STR(bytes_for(0x1b, false), "\033");
    CHECK_STR(bytes_for(0x03, false), "\003");
    CHECK_STR(bytes_for(0, false), "");
    CHECK_STR(bytes_for(-1, false), "");
}

static void test_bytes_special() {
    // 终端的 VERASE 是 0x7f,不是 8
    CHECK_STR(bytes_for(8, false), "\x7f");
    CHECK_STR(bytes_for(127, false), "\033[3~");  // Delete
    CHECK_STR(bytes_for('\n', false), "\r");      // Enter 发 CR
    CHECK_STR(bytes_for('\t', false), "\t");
}

static void test_bytes_cursor_keys() {
    CHECK_STR(bytes_for(AK_UP, false), "\033[A");
    CHECK_STR(bytes_for(AK_UP, true), "\033OA");     // DECCKM 开着
    CHECK_STR(bytes_for(AK_DOWN, true), "\033OB");
    CHECK_STR(bytes_for(AK_RIGHT, true), "\033OC");
    CHECK_STR(bytes_for(AK_LEFT, true), "\033OD");
    CHECK_STR(bytes_for(AK_HOME, false), "\033[H");
    CHECK_STR(bytes_for(AK_HOME, true), "\033OH");
    CHECK_STR(bytes_for(AK_END, false), "\033[F");
    CHECK_STR(bytes_for(AK_END, true), "\033OF");
    CHECK_STR(bytes_for(AK_PAGE_UP, true), "\033[5~");  // 翻页不吃 DECCKM
    CHECK_STR(bytes_for(AK_PAGE_DOWN, false), "\033[6~");
}

static void test_bytes_appkeys() {
    CHECK_STR(bytes_for(AK_CTRL_I, false), "\t");
    CHECK_STR(bytes_for(AK_CTRL_ENTER, false), "\r");
    CHECK_STR(bytes_for(kKeyInsert, false), "\033[2~");
    CHECK_STR(bytes_for(kKeyF1, false), "\033OP");
    CHECK_STR(bytes_for(kKeyF2, false), "\033OQ");
    CHECK_STR(bytes_for(kKeyF3, false), "\033OR");
    CHECK_STR(bytes_for(kKeyF4, false), "\033OS");
    CHECK_STR(bytes_for(kKeyF5, false), "\033[15~");
    // F10 是终端菜单,不进 shell
    CHECK_STR(bytes_for(kKeyF10, false), "");
    CHECK_STR(bytes_for(kKeyF11, false), "\033[23~");
    CHECK_STR(bytes_for(kKeyF12, false), "\033[24~");
}

static void test_bytes_alt() {
    CHECK_STR(bytes_for(kKeyAltBase + 'b', false), "\033b");
    CHECK_STR(bytes_for(kKeyAltBase + '1', false), "\0331");
}

static void test_bytes_terminal_only() {
    // 退出 / 背光 / 回看 / IME 开关都不进 pty
    CHECK_STR(bytes_for(kKeyQuit, false), "");
    CHECK_STR(bytes_for(kKeyBacklightUp, false), "");
    CHECK_STR(bytes_for(kKeyBacklightDown, false), "");
    CHECK_STR(bytes_for(kKeyScrollLineUp, false), "");
    CHECK_STR(bytes_for(kKeyScrollBottom, false), "");
    CHECK_STR(bytes_for(AK_IME_TOGGLE, false), "");
    CHECK_STR(bytes_for(AK_TRAD_TOGGLE, false), "");
    // Ctrl+/ 在 xterm 里是 0x1f(readline 的 undo)
    CHECK_STR(bytes_for(AK_SEARCH, false), "\x1f");
    CHECK_STR(bytes_for(AK_HELP, false), "");
}

// ------------------------------------------------------- 长按转符号 / 回看

static void test_hold_symbol() {
    CHECK_INT(hold_symbol(KEY_Q), '/');
    CHECK_INT(hold_symbol(KEY_W), '?');
    CHECK_INT(hold_symbol(KEY_A), 0);   // 不在 [_SYM] 层里
    CHECK_INT(hold_symbol(KEY_M), '"');
    CHECK_INT(hold_symbol(KEY_V), '<');
    // 每个有符号的键都必须能报出要抹掉的基础字符
    CHECK_INT(base_char(KEY_Q), 'q');
    CHECK_INT(base_char(KEY_M), 'm');
    CHECK_INT(base_char(KEY_A), 0);
    CHECK_INT(base_char(KEY_UP), 0);
}

static void test_scroll_lines() {
    CHECK_INT(scroll_lines(kKeyScrollLineUp, 24), 1);
    CHECK_INT(scroll_lines(kKeyScrollLineDown, 24), -1);
    CHECK_INT(scroll_lines(kKeyScrollPageUp, 24), 23);
    CHECK_INT(scroll_lines(kKeyScrollPageDown, 24), -23);
    CHECK_INT(scroll_lines(kKeyScrollTop, 24), 1000000);
    CHECK_INT(scroll_lines(kKeyScrollBottom, 24), -1000000);
    CHECK_INT(scroll_lines(AK_UP, 24), 0);
    // rows 太小的时候翻页至少挪一行
    CHECK_INT(scroll_lines(kKeyScrollPageUp, 1), 1);
    CHECK_INT(scroll_lines(kKeyScrollPageDown, 0), -1);
}

int main() {
    test_consumer_keys();
    test_letters();
    test_digits();
    test_punctuation();
    test_specials();
    test_arrows_plain();
    test_scrollback_keys();
    test_ctrl_letters();
    test_fullwidth_toggle();
    test_alt();
    test_fkeys();
    test_bytes_printable();
    test_bytes_special();
    test_bytes_cursor_keys();
    test_bytes_appkeys();
    test_bytes_alt();
    test_bytes_terminal_only();
    test_hold_symbol();
    test_scroll_lines();

    std::printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
