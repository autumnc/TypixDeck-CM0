// 宿主机上的 VT 核心测试。只链 src/vt.cpp,不碰 LVGL —— 这样解析器的行为
// 能在交叉编译之前就先定下来。
//
//   cmake -S . -B build-host -DLVGLTERM_BUILD_TESTS=ON && cmake --build build-host
//   ./build-host/vt_test

#include "vt.h"

#include <clocale>
#include <cstdio>
#include <cstring>
#include <string>

using term::Cell;
using term::kAttrWideTail;
using term::palette_index;
using term::is_palette;
using term::Vt;

static int g_pass = 0;
static int g_fail = 0;

static std::string show(const std::string &s) {
    std::string o = "\"";
    for(char c : s) {
        const unsigned char u = (unsigned char)c;
        if(u == 0x1b) o += "\\e";
        else if(u == '\n') o += "\\n";
        else if(u == '\r') o += "\\r";
        else if(u < 0x20) {
            char b[8];
            std::snprintf(b, sizeof(b), "\\x%02x", u);
            o += b;
        } else if(u < 0x80) {
            o += (char)u;
        } else {
            o += (char)u;  // UTF-8 原样打出来就行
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

// 从 C 字符串喂进去,省掉每次手写长度
static void feed(Vt &vt, const char *s) { vt.feed(s, std::strlen(s)); }

static const Cell *cell(const Vt &vt, int y, int x) {
    const Cell *r = vt.display_row(y);
    return r ? &r[x] : nullptr;
}

// ---------------------------------------------------------------- 基本打印

static void test_plain() {
    Vt vt(10, 3);
    feed(vt, "hello");
    CHECK_INT(vt.cursor_x(), 5);
    CHECK_INT(vt.cursor_y(), 0);
    CHECK_STR(vt.row_text(0), "hello");
    CHECK_STR(vt.row_text(1), "");
}

static void test_crlf() {
    Vt vt(10, 3);
    feed(vt, "ab\r\ncd");
    CHECK_INT(vt.cursor_y(), 1);
    CHECK_STR(vt.row_text(0), "ab");
    CHECK_STR(vt.row_text(1), "cd");
}

static void test_backspace() {
    Vt vt(10, 2);
    feed(vt, "abc\b\bX");
    CHECK_STR(vt.row_text(0), "aXc");
    CHECK_INT(vt.cursor_x(), 2);
}

static void test_tab() {
    Vt vt(20, 2);
    feed(vt, "a\tb");
    CHECK_INT(vt.cursor_x(), 9);
    CHECK_STR(vt.row_text(0), "a       b");
}

// 延迟折行:xterm 写到最后一列不立刻换行,光标停在最后一列等下一个字符。
static void test_deferred_wrap() {
    Vt vt(5, 3);
    feed(vt, "abcde");
    CHECK_INT(vt.cursor_y(), 0);
    CHECK_INT(vt.cursor_x(), 4);
    feed(vt, "f");
    CHECK_INT(vt.cursor_y(), 1);
    CHECK_INT(vt.cursor_x(), 1);
    CHECK_STR(vt.row_text(0), "abcde");
    CHECK_STR(vt.row_text(1), "f");
}

// 回到行首/光标定位要把「待折行」旗子清掉
static void test_wrap_flag_cleared() {
    Vt vt(5, 3);
    feed(vt, "abcde");
    feed(vt, "\033[1;1H");
    feed(vt, "X");
    CHECK_INT(vt.cursor_y(), 0);
    CHECK_STR(vt.row_text(0), "Xbcde");
    CHECK_STR(vt.row_text(1), "");

    Vt vt2(5, 3);
    feed(vt2, "abcde\r Z");
    CHECK_INT(vt2.cursor_y(), 0);
    CHECK_STR(vt2.row_text(0), " Zcde");
}

// ---------------------------------------------------------------- UTF-8

static void test_utf8_latin() {
    Vt vt(10, 2);
    feed(vt, "\xc3\xa9");  // é
    CHECK_INT(vt.cursor_x(), 1);
    CHECK_STR(vt.row_text(0), "\xc3\xa9");
}

// 多字节序列被 feed() 拆开也必须拼回来
static void test_utf8_split() {
    Vt vt(10, 2);
    const char *s = "\xe4\xb8\xad\xe6\x96\x87";  // 中文
    for(size_t i = 0; i < std::strlen(s); ++i) vt.feed(s + i, 1);
    CHECK_INT(vt.cursor_x(), 4);
    CHECK_STR(vt.row_text(0), "中文");
}

static void test_utf8_invalid() {
    Vt vt(10, 2);
    feed(vt, "a\x80\x80\xffz");  // 孤立的续字节和 0xff 都丢掉
    CHECK_INT(vt.cursor_x(), 2);
    CHECK_STR(vt.row_text(0), "az");
}

static void test_cjk_width() {
    Vt vt(10, 2);
    feed(vt, "中文");
    CHECK_INT(vt.cursor_x(), 4);
    CHECK_STR(vt.row_text(0), "中文");
    CHECK_INT((int)vt.row_text(0).size(), 6);  // 两个汉字各 3 字节
    CHECK(cell(vt, 0, 1) != nullptr && (cell(vt, 0, 1)->attr & kAttrWideTail));
    CHECK(cell(vt, 0, 3) != nullptr && (cell(vt, 0, 3)->attr & kAttrWideTail));
    CHECK(cell(vt, 0, 0) != nullptr && !(cell(vt, 0, 0)->attr & kAttrWideTail));
}

// 尾部放不下一个双宽字时,先补空再折到下一行
static void test_cjk_wrap() {
    Vt vt(5, 3);
    feed(vt, "abcd中");
    CHECK_INT(vt.cursor_y(), 1);
    CHECK_STR(vt.row_text(0), "abcd");
    CHECK_STR(vt.row_text(1), "中");
}

// 往一个已存在的双宽字上写单宽字符,不能留下半个字
static void test_cjk_clobber() {
    Vt vt(10, 2);
    feed(vt, "中文");
    feed(vt, "\033[1;3HX");  // 盖住「文」的左半格,它的右半格要跟着清掉
    CHECK_STR(vt.row_text(0), "中X");

    Vt vt2(10, 2);
    feed(vt2, "中文");
    feed(vt2, "\033[1;2HY");  // 盖住「中」的右半格,「中」的左半格要跟着清掉
    CHECK_STR(vt2.row_text(0), " Y文");
}

// ---------------------------------------------------------------- SGR

static void test_sgr_palette() {
    Vt vt(10, 2);
    feed(vt, "\033[31;42mX\033[0m");
    const Cell *c = cell(vt, 0, 0);
    CHECK(c != nullptr && is_palette(c->fg));
    CHECK_INT(c ? palette_index(c->fg) : -1, 1);
    CHECK_INT(c ? palette_index(c->bg) : -1, 2);
    // 复位之后回到默认
    const Cell *d = cell(vt, 0, 1);
    CHECK_INT(d ? palette_index(d->fg) : -1, 7);
    CHECK_INT(d ? palette_index(d->bg) : -1, 0);
}

static void test_sgr_bright_and_reset() {
    Vt vt(10, 2);
    feed(vt, "\033[91;104mX");
    const Cell *c = cell(vt, 0, 0);
    CHECK_INT(c ? palette_index(c->fg) : -1, 9);
    CHECK_INT(c ? palette_index(c->bg) : -1, 12);

    feed(vt, "\033[39;49mY");
    const Cell *d = cell(vt, 0, 1);
    CHECK_INT(d ? palette_index(d->fg) : -1, 7);
    CHECK_INT(d ? palette_index(d->bg) : -1, 0);
}

static void test_sgr_256() {
    Vt vt(10, 2);
    feed(vt, "\033[38;5;196;48;5;22mZ");
    const Cell *c = cell(vt, 0, 0);
    CHECK_INT(c ? palette_index(c->fg) : -1, 196);
    CHECK_INT(c ? palette_index(c->bg) : -1, 22);
}

static void test_sgr_truecolor() {
    Vt vt(10, 2);
    feed(vt, "\033[38;2;10;20;30mZ");
    const Cell *c = cell(vt, 0, 0);
    CHECK(c != nullptr && !is_palette(c->fg));
    CHECK_INT(c ? (long)c->fg : -1, 0x0a141e);
}

static void test_sgr_empty_resets() {
    Vt vt(10, 2);
    feed(vt, "\033[1;4;31m");
    feed(vt, "\033[m");
    CHECK_INT(vt.cursor_x(), 0);
    // 复位之后没有属性,再写字是默认色
    feed(vt, "A");
    const Cell *c = cell(vt, 0, 0);
    CHECK_INT(c ? (long)c->attr : -1, 0);
    CHECK_INT(c ? palette_index(c->fg) : -1, 7);
}

// CSI 里空参数(CSI 1;;3 m)不能把后面的参数吃掉
static void test_sgr_empty_param() {
    Vt vt(10, 2);
    feed(vt, "\033[1;;31mX");
    const Cell *c = cell(vt, 0, 0);
    CHECK_INT(c ? palette_index(c->fg) : -1, 1);
    CHECK_INT(c ? (long)c->attr : -1, 0);  // 中间那个空参数当 0,复位了粗体
}

static void test_sgr_attrs() {
    Vt vt(10, 2);
    feed(vt, "\033[1;3;4;7mA");
    const Cell *a = cell(vt, 0, 0);
    CHECK(a != nullptr && (a->attr & term::kAttrBold));
    CHECK(a != nullptr && (a->attr & term::kAttrItalic));
    CHECK(a != nullptr && (a->attr & term::kAttrUnderline));
    CHECK(a != nullptr && (a->attr & term::kAttrInverse));

    // 3 要能被单独关掉(23),不能连累别的属性
    feed(vt, "\033[23mB");
    const Cell *b = cell(vt, 0, 1);
    CHECK(b != nullptr && !(b->attr & term::kAttrItalic));
    CHECK(b != nullptr && (b->attr & term::kAttrBold));

    feed(vt, "\033[22;24;27mC");
    const Cell *c = cell(vt, 0, 2);
    CHECK_INT(c ? (long)c->attr : -1, 0);
}

static void test_sgr_extended_attrs() {
    // 2 暗色 / 5 闪烁 / 9 删除线:解析层只负责置位。
    Vt vt(10, 3);
    feed(vt, "\033[2;5;9mA");
    const Cell *a = cell(vt, 0, 0);
    CHECK(a != nullptr && (a->attr & term::kAttrDim));
    CHECK(a != nullptr && (a->attr & term::kAttrBlink));
    CHECK(a != nullptr && (a->attr & term::kAttrStrike));

    // 22 关掉粗体+暗色,别的属性不受影响。
    feed(vt, "\033[22mB");
    const Cell *b = cell(vt, 0, 1);
    CHECK(b != nullptr && !(b->attr & term::kAttrDim));
    CHECK(b != nullptr && (b->attr & term::kAttrBlink));
    CHECK(b != nullptr && (b->attr & term::kAttrStrike));

    // 25 关闪烁 / 29 关删除线。
    feed(vt, "\033[25;29mC");
    const Cell *c = cell(vt, 0, 2);
    CHECK_INT(c ? (long)c->attr : -1, 0);
}

// ---------------------------------------------------------------- 光标/擦除

static void test_cup() {
    Vt vt(10, 5);
    feed(vt, "\033[3;4Hx");
    CHECK_INT(vt.cursor_y(), 2);
    CHECK_INT(vt.cursor_x(), 4);
    CHECK_STR(vt.row_text(2), "   x");
}

static void test_cup_home_and_clamp() {
    Vt vt(10, 5);
    feed(vt, "\033[99;99H");
    CHECK_INT(vt.cursor_y(), 4);
    CHECK_INT(vt.cursor_x(), 9);
    feed(vt, "\033[H");
    CHECK_INT(vt.cursor_y(), 0);
    CHECK_INT(vt.cursor_x(), 0);
    // CSI 0;0H 也是回家
    feed(vt, "\033[9;9H\033[0;0H");
    CHECK_INT(vt.cursor_y(), 0);
    CHECK_INT(vt.cursor_x(), 0);
}

static void test_cursor_motion() {
    Vt vt(10, 5);
    feed(vt, "\033[3;3H");
    feed(vt, "\033[2A");
    CHECK_INT(vt.cursor_y(), 0);
    feed(vt, "\033[1B");
    CHECK_INT(vt.cursor_y(), 1);
    feed(vt, "\033[4C");
    CHECK_INT(vt.cursor_x(), 6);
    feed(vt, "\033[2D");
    CHECK_INT(vt.cursor_x(), 4);
    feed(vt, "\033[1E");
    CHECK_INT(vt.cursor_x(), 0);
    CHECK_INT(vt.cursor_y(), 2);
    feed(vt, "\033[1F");
    CHECK_INT(vt.cursor_y(), 1);
    feed(vt, "\033[5G");
    CHECK_INT(vt.cursor_x(), 4);
    feed(vt, "\033[4d");
    CHECK_INT(vt.cursor_y(), 3);
}

static void test_cha_backtick() {
    Vt vt(10, 3);
    feed(vt, "\033[1;5H\033[`");
    CHECK_INT(vt.cursor_x(), 0);
    feed(vt, "\033[7`");
    CHECK_INT(vt.cursor_x(), 6);
}

static void test_ed_el() {
    Vt vt(8, 3);
    feed(vt, "aaaa\r\nbbbb\r\ncccc");
    feed(vt, "\033[2;1H");
    feed(vt, "\033[J");  // 光标到屏幕尾
    CHECK_STR(vt.row_text(0), "aaaa");
    CHECK_STR(vt.row_text(1), "");
    CHECK_STR(vt.row_text(2), "");

    Vt vt2(8, 3);
    feed(vt2, "aaaa\r\nbbbb\r\ncccc");
    feed(vt2, "\033[2;5H\033[1J");  // 屏首到光标
    CHECK_STR(vt2.row_text(0), "");
    CHECK_STR(vt2.row_text(1), "");
    CHECK_STR(vt2.row_text(2), "cccc");

    Vt vt3(8, 2);
    feed(vt3, "abcdef\033[1;3H\033[K");
    CHECK_STR(vt3.row_text(0), "ab");

    Vt vt4(8, 2);
    feed(vt4, "abcdef\033[1;3H\033[1K");
    CHECK_STR(vt4.row_text(0), "   def");

    Vt vt5(8, 2);
    feed(vt5, "abcdef\033[1;3H\033[2K");
    CHECK_STR(vt5.row_text(0), "");
}

// 擦除用的是当前底色(BCE),应用指望这个
static void test_bce() {
    Vt vt(4, 2);
    feed(vt, "\033[41m\033[2J");
    const Cell *c = cell(vt, 0, 0);
    CHECK_INT(c ? palette_index(c->bg) : -1, 1);
}

// ---------------------------------------------------------------- 插入/删除

static void test_ich_dch() {
    Vt vt(8, 2);
    feed(vt, "abcdef\033[1;2H\033[2@");
    CHECK_STR(vt.row_text(0), "a  bcdef");
    feed(vt, "\033[2P");
    CHECK_STR(vt.row_text(0), "abcdef");

    // 插到装不下为止:右边被挤出去的字符就没了
    Vt vt2(6, 2);
    feed(vt2, "abcdef\033[1;1H\033[2@");
    CHECK_STR(vt2.row_text(0), "  abcd");
    feed(vt2, "\033[2P");
    CHECK_STR(vt2.row_text(0), "abcd");
}

static void test_ech() {
    Vt vt(8, 2);
    feed(vt, "abcdef\033[1;2H\033[3X");
    CHECK_STR(vt.row_text(0), "a   ef");
}

static void test_il_dl() {
    Vt vt(8, 4);
    feed(vt, "aaaa\r\nbbbb\r\ncccc\r\ndddd");
    feed(vt, "\033[2;1H\033[L");  // 在第 1 行插一行
    CHECK_STR(vt.row_text(0), "aaaa");
    CHECK_STR(vt.row_text(1), "");
    CHECK_STR(vt.row_text(2), "bbbb");
    CHECK_STR(vt.row_text(3), "cccc");

    Vt vt2(8, 4);
    feed(vt2, "aaaa\r\nbbbb\r\ncccc\r\ndddd");
    feed(vt2, "\033[2;1H\033[2M");  // 从第 1 行删两行
    CHECK_STR(vt2.row_text(0), "aaaa");
    CHECK_STR(vt2.row_text(1), "dddd");
    CHECK_STR(vt2.row_text(2), "");
    CHECK_STR(vt2.row_text(3), "");
}

static void test_irm() {
    Vt vt(8, 2);
    feed(vt, "abcdef\033[1;2H");
    feed(vt, "\033[4h");  // 进入插入模式
    feed(vt, "XY");
    CHECK_STR(vt.row_text(0), "aXYbcdef");
    feed(vt, "\033[4l");
    feed(vt, "\033[1;1HZ");
    CHECK_STR(vt.row_text(0), "ZXYbcdef");
}

// ---------------------------------------------------------------- 滚动

static void test_scroll_full_screen() {
    Vt vt(4, 3);
    feed(vt, "1111\r\n2222\r\n3333\r\n4444");
    CHECK_STR(vt.row_text(0), "2222");
    CHECK_STR(vt.row_text(1), "3333");
    CHECK_STR(vt.row_text(2), "4444");
}

// 滚动区域里的滚动不整屏,也不进回看
static void test_scroll_region() {
    Vt vt(4, 4);
    feed(vt, "\033[2;3r");
    CHECK_INT(vt.cursor_y(), 0);  // DECSTBM 之后光标回原点
    feed(vt, "\033[2;1H");
    feed(vt, "aa\r\nbb\r\ncc");
    CHECK_STR(vt.row_text(0), "");
    CHECK_STR(vt.row_text(1), "bb");
    CHECK_STR(vt.row_text(2), "cc");
    CHECK_STR(vt.row_text(3), "");
    CHECK_INT(vt.scrollback_lines(), 0);
}

static void test_scroll_region_bounds() {
    Vt vt(4, 5);
    feed(vt, "\033[2;4r");
    // 区域外(第 5 行)的光标往下走不滚动
    feed(vt, "\033[5;1Hx");
    CHECK_INT(vt.cursor_y(), 4);
    CHECK_STR(vt.row_text(4), "x");
    // 区域上界之下光标往上被挡住
    feed(vt, "\033[3;1H\033[9A");
    CHECK_INT(vt.cursor_y(), 1);
}

static void test_su_sd() {
    Vt vt(4, 4);
    feed(vt, "\033[2;3r");  // 区域 1..2
    feed(vt, "\033[2;1Haa\r\nbb");
    CHECK_STR(vt.row_text(1), "aa");
    CHECK_STR(vt.row_text(2), "bb");
    feed(vt, "\033[S");  // 区域内上滚一行
    CHECK_STR(vt.row_text(1), "bb");
    CHECK_STR(vt.row_text(2), "");
    feed(vt, "\033[T");  // 再滚回来
    CHECK_STR(vt.row_text(1), "");
    CHECK_STR(vt.row_text(2), "bb");
}

static void test_reverse_index() {
    Vt vt(4, 3);
    feed(vt, "aaa\r\nbbb\r\nccc");
    feed(vt, "\033[1;1H\033M");  // 顶上再往上 = 整屏下滚一行
    CHECK_STR(vt.row_text(0), "");
    CHECK_STR(vt.row_text(1), "aaa");
    CHECK_STR(vt.row_text(2), "bbb");
}

static void test_ind_nel() {
    Vt vt(6, 3);
    feed(vt, "ab\033D");   // IND:只下移,列不变
    CHECK_INT(vt.cursor_y(), 1);
    CHECK_INT(vt.cursor_x(), 2);
    feed(vt, "\033E");     // NEL:回车 + 下移
    CHECK_INT(vt.cursor_y(), 2);
    CHECK_INT(vt.cursor_x(), 0);
}

// ---------------------------------------------------------------- 备用屏

static void test_alt_screen() {
    Vt vt(8, 3);
    feed(vt, "main");
    CHECK(!vt.alt_screen());

    feed(vt, "\033[?1049h");
    CHECK(vt.alt_screen());
    CHECK_STR(vt.row_text(0), "");  // 进来是干净的
    feed(vt, "vim");
    CHECK_STR(vt.row_text(0), "vim");

    feed(vt, "\033[?1049l");
    CHECK(!vt.alt_screen());
    CHECK_STR(vt.row_text(0), "main");
    CHECK_INT(vt.cursor_x(), 4);  // 光标也回到进之前的位置
}

// 备用屏里的输出不进回看
static void test_alt_no_scrollback() {
    Vt vt(4, 2);
    feed(vt, "\033[?1049h");
    feed(vt, "aa\r\nbb\r\ncc\r\ndd\r\nee");
    CHECK_INT(vt.scrollback_lines(), 0);
    feed(vt, "\033[?1049l");
    CHECK_INT(vt.scrollback_lines(), 0);
}

static void test_alt_1047() {
    Vt vt(8, 3);
    feed(vt, "main\033[?1047h");
    CHECK(vt.alt_screen());
    CHECK_STR(vt.row_text(0), "");
    feed(vt, "alt\033[?1047l");
    CHECK(!vt.alt_screen());
    CHECK_STR(vt.row_text(0), "main");
}

// ---------------------------------------------------------------- 回看

static void test_scrollback() {
    Vt vt(4, 2);
    feed(vt, "aa\r\nbb\r\ncc\r\ndd");
    CHECK_INT(vt.scrollback_lines(), 2);
    CHECK_STR(vt.row_text(0), "cc");
    CHECK_STR(vt.row_text(1), "dd");
    CHECK(!vt.viewing_scrollback());

    vt.scroll_view(1);
    CHECK(vt.viewing_scrollback());
    CHECK_STR(vt.row_text(0), "bb");
    CHECK_STR(vt.row_text(1), "cc");
    CHECK(!vt.cursor_visible());  // 翻历史时藏光标

    vt.set_view_offset(2);
    CHECK_STR(vt.row_text(0), "aa");
    CHECK_STR(vt.row_text(1), "bb");

    vt.set_view_offset(999);  // 到头了就不动了
    CHECK_INT(vt.view_offset(), 2);

    vt.scroll_to_bottom();
    CHECK(!vt.viewing_scrollback());
    CHECK_STR(vt.row_text(0), "cc");
    CHECK(vt.cursor_visible());
}

// 翻着历史的时候来了新输出:视图要钉在原来那些行上
static void test_scrollback_anchored() {
    Vt vt(4, 2);
    feed(vt, "aa\r\nbb\r\ncc\r\ndd");
    vt.set_view_offset(2);
    CHECK_STR(vt.row_text(0), "aa");
    feed(vt, "\r\nee\r\nff");
    CHECK_INT(vt.view_offset(), 4);
    CHECK_STR(vt.row_text(0), "aa");
    CHECK_STR(vt.row_text(1), "bb");
}

static void test_scrollback_cap() {
    Vt vt(4, 2);
    for(int i = 0; i < 1500; ++i) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%d\r\n", i);
        feed(vt, buf);
    }
    CHECK_INT(vt.scrollback_lines(), 1000);
}

// 灌 n 行带换行的文本进 4x2 的屏。第 i 行的换行会把上一行顶进回看(所以 n 行
// 换来 n-1 行回看)。
static void fill_lines(Vt &vt, int n) {
    for(int i = 0; i < n; ++i) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%d\r\n", i);
        feed(vt, buf);
    }
}

// 设置界面把回看行数调小:多出来的行**立刻**丢掉,不是等下次满了才生效。
static void test_scrollback_limit() {
    Vt vt(4, 2);
    fill_lines(vt, 30);
    CHECK_INT(vt.scrollback_lines(), 29);

    vt.set_scrollback_limit(5);
    CHECK_INT(vt.scrollback_lines(), 5);

    // 调大不会凭空长出旧行,但之后再滚动的会照新上限留着
    vt.set_scrollback_limit(10);
    CHECK_INT(vt.scrollback_lines(), 5);
    fill_lines(vt, 20);
    CHECK_INT(vt.scrollback_lines(), 10);

    // 调小 0 当 1 —— 回看缓冲区不能是「没有」
    vt.set_scrollback_limit(0);
    CHECK_INT(vt.scrollback_lines(), 1);
}

// 正在回看的时候把上限调小:视图锚的是「距底多少行」,丢多少就跟着往回退多少,
// 看的还是原来那段内容。
static void test_scrollback_limit_while_viewing() {
    Vt vt(4, 2);
    fill_lines(vt, 21);
    CHECK_INT(vt.scrollback_lines(), 20);

    vt.scroll_view(15);
    CHECK_INT(vt.view_offset(), 15);

    vt.set_scrollback_limit(10);  // 丢掉 10 行,offset 退到 5
    CHECK_INT(vt.scrollback_lines(), 10);
    CHECK_INT(vt.view_offset(), 5);

    // 丢掉的行比 offset 还多的时候视图被顶到底,但结果不能是负数
    vt.scroll_view(10);           // 想去 15,缓冲区只有 10,夹在 10
    CHECK_INT(vt.view_offset(), 10);
    vt.set_scrollback_limit(1);   // 丢掉 9 行,10 - 9 = 1
    CHECK_INT(vt.scrollback_lines(), 1);
    CHECK_INT(vt.view_offset(), 1);

    vt.scroll_to_bottom();
    CHECK_INT(vt.view_offset(), 0);
}

static void test_ed3_clears_scrollback() {
    Vt vt(4, 2);
    feed(vt, "aa\r\nbb\r\ncc\r\ndd");
    CHECK_INT(vt.scrollback_lines(), 2);
    feed(vt, "\033[3J");
    CHECK_INT(vt.scrollback_lines(), 0);
}

// ---------------------------------------------------------------- 应答

static void test_dsr_cpr() {
    Vt vt(10, 5);
    feed(vt, "\033[3;4H");
    feed(vt, "\033[6n");
    std::string out;
    CHECK(vt.take_reply(out));
    CHECK_STR(out, "\033[3;4R");
    CHECK(!vt.take_reply(out));
    CHECK_STR(out, "\033[3;4R");  // 取空的时候不动 out
}

static void test_dsr_status() {
    Vt vt(10, 5);
    feed(vt, "\033[5n");
    std::string out;
    CHECK(vt.take_reply(out));
    CHECK_STR(out, "\033[0n");
}

static void test_da() {
    Vt vt(10, 5);
    feed(vt, "\033[c");
    std::string out;
    CHECK(vt.take_reply(out));
    // 62 = VT220 级,4 = 支持 sixel(yazi/chafa 靠它判断能不能直接发图)
    CHECK_STR(out, "\033[?62;4c");
}

// CPR 在 origin mode 下报的是相对滚动区域的行号
static void test_cpr_origin_mode() {
    Vt vt(10, 10);
    feed(vt, "\033[3;8r");
    feed(vt, "\033[?6h");   // 原点模式
    feed(vt, "\033[2;1H");
    feed(vt, "\033[6n");
    std::string out;
    CHECK(vt.take_reply(out));
    CHECK_STR(out, "\033[2;1R");
}

// ---------------------------------------------------------------- 模式

static void test_decckm() {
    Vt vt(10, 2);
    CHECK(!vt.app_cursor_keys());
    feed(vt, "\033[?1h");
    CHECK(vt.app_cursor_keys());
    feed(vt, "\033[?1l");
    CHECK(!vt.app_cursor_keys());
}

static void test_bracketed_paste() {
    Vt vt(10, 2);
    CHECK(!vt.bracketed_paste());
    feed(vt, "\033[?2004h");
    CHECK(vt.bracketed_paste());
    feed(vt, "\033[?2004l");
    CHECK(!vt.bracketed_paste());
}

static void test_cursor_visibility() {
    Vt vt(10, 2);
    CHECK(vt.cursor_visible());
    feed(vt, "\033[?25l");
    CHECK(!vt.cursor_visible());
    feed(vt, "\033[?25h");
    CHECK(vt.cursor_visible());
}

static void test_autowrap_off() {
    Vt vt(4, 3);
    feed(vt, "\033[?7l");
    feed(vt, "abcdef");
    CHECK_INT(vt.cursor_y(), 0);
    CHECK_STR(vt.row_text(0), "abcf");  // 溢出的字符盖在最后一列上
    feed(vt, "\033[?7h");
    CHECK_STR(vt.row_text(1), "");
}

static void test_lnm() {
    Vt vt(6, 3);
    feed(vt, "\033[20habc\nd");
    CHECK_INT(vt.cursor_x(), 1);
    CHECK_STR(vt.row_text(1), "d");
}

static void test_origin_mode_cup() {
    Vt vt(10, 10);
    feed(vt, "\033[3;8r");
    feed(vt, "\033[?6h");
    feed(vt, "\033[1;1H");
    CHECK_INT(vt.cursor_y(), 2);  // 区域的顶
    feed(vt, "\033[99;1H");
    CHECK_INT(vt.cursor_y(), 7);  // 区域的底
    feed(vt, "\033[?6l");
    feed(vt, "\033[1;1H");
    CHECK_INT(vt.cursor_y(), 0);
}

// ---------------------------------------------------------------- 字符集

static void test_dec_graphics() {
    Vt vt(8, 2);
    feed(vt, "\033(0qq");
    CHECK_STR(vt.row_text(0), "\xe2\x94\x80\xe2\x94\x80");  // ──
    feed(vt, "\033(Bqq");  // 切回 ASCII
    CHECK_STR(vt.row_text(0), "\xe2\x94\x80\xe2\x94\x80qq");
}

static void test_so_si() {
    Vt vt(8, 2);
    feed(vt, "\033)0");   // G1 = 制图符
    feed(vt, "\016q");    // SO:切到 G1
    feed(vt, "\017q");    // SI:切回 G0
    CHECK_STR(vt.row_text(0), "\xe2\x94\x80q");
}

// ---------------------------------------------------------------- 保存/恢复

static void test_save_restore_esc78() {
    Vt vt(10, 4);
    feed(vt, "\033[2;3H\033[31m\0337");
    feed(vt, "\033[4;1H\033[32mX");
    feed(vt, "\0338");
    CHECK_INT(vt.cursor_y(), 1);
    CHECK_INT(vt.cursor_x(), 2);
    feed(vt, "Y");
    const Cell *c = cell(vt, 1, 2);
    CHECK_INT(c ? palette_index(c->fg) : -1, 1);  // 颜色也一起回来了
}

static void test_save_restore_csi_su() {
    Vt vt(10, 4);
    feed(vt, "\033[3;5H\033[s\033[1;1H\033[u");
    CHECK_INT(vt.cursor_y(), 2);
    CHECK_INT(vt.cursor_x(), 4);
}

static void test_1048() {
    Vt vt(10, 4);
    feed(vt, "\033[4;3H\033[?1048h\033[1;1H\033[?1048l");
    CHECK_INT(vt.cursor_y(), 3);
    CHECK_INT(vt.cursor_x(), 2);
}

// ---------------------------------------------------------------- 复位

static void test_soft_reset() {
    Vt vt(10, 4);
    feed(vt, "\033[31m\033[?1h\033[3;3r");
    feed(vt, "\033[!p");
    CHECK(!vt.app_cursor_keys());
    feed(vt, "X");
    const Cell *c = cell(vt, 0, 0);
    CHECK_INT(c ? palette_index(c->fg) : -1, 7);
}

static void test_hard_reset() {
    Vt vt(10, 4);
    feed(vt, "hello\r\nworld\r\nx\r\ny\r\nz");
    CHECK_INT(vt.scrollback_lines(), 1);
    feed(vt, "\033c");
    CHECK_STR(vt.row_text(0), "");
    CHECK_STR(vt.row_text(1), "");
    CHECK_INT(vt.scrollback_lines(), 0);
    CHECK_INT(vt.cursor_x(), 0);
    CHECK_INT(vt.cursor_y(), 0);
    CHECK(!vt.alt_screen());
}

// ---------------------------------------------------------------- 尺寸

static void test_resize() {
    Vt vt(4, 2);
    feed(vt, "ab\r\ncd");
    vt.resize(6, 3);
    CHECK_INT(vt.cols(), 6);
    CHECK_INT(vt.rows(), 3);
    CHECK_STR(vt.row_text(0), "ab");
    CHECK_STR(vt.row_text(1), "cd");
    CHECK_STR(vt.row_text(2), "");

    vt.resize(3, 1);
    CHECK_STR(vt.row_text(0), "ab");

    // 缩了之后光标还在屏里
    CHECK_INT(vt.cursor_y(), 0);
}

// 宽度变了之后回看里存的老行也要跟着对齐,否则渲染按新 _cols 读会越界
static void test_resize_scrollback() {
    Vt vt(6, 2);
    feed(vt, "aaaaaa\r\nbbbbbb\r\ncc");
    CHECK_INT(vt.scrollback_lines(), 1);

    vt.resize(10, 2);
    vt.set_view_offset(1);
    CHECK_STR(vt.row_text(0), "aaaaaa");

    vt.resize(3, 2);
    vt.set_view_offset(1);
    CHECK_STR(vt.row_text(0), "aaa");
}

static void test_resize_keeps_scroll_region_sane() {
    Vt vt(10, 10);
    feed(vt, "\033[3;8r");
    vt.resize(10, 4);
    feed(vt, "\033[1;1H");
    feed(vt, "\033[99;1H");
    CHECK(vt.cursor_y() <= 3);
}

// ---------------------------------------------------------------- 脏行

static void test_dirty() {
    Vt vt(8, 3);
    CHECK(vt.row_dirty(0));  // 刚建好整屏都脏
    vt.clear_dirty();
    CHECK(!vt.row_dirty(0));
    CHECK(!vt.row_dirty(1));
    CHECK(!vt.row_dirty(2));

    feed(vt, "x");
    CHECK(vt.row_dirty(0));
    CHECK(!vt.row_dirty(1));

    vt.clear_dirty();
    feed(vt, "\033[2;1Hy");
    CHECK(!vt.row_dirty(0));
    CHECK(vt.row_dirty(1));
    CHECK(!vt.row_dirty(2));

    vt.clear_dirty();
    feed(vt, "\033[2J");
    CHECK(vt.row_dirty(0));
    CHECK(vt.row_dirty(2));

    // 翻历史要整屏重画
    Vt vt2(4, 2);
    feed(vt2, "aa\r\nbb\r\ncc\r\ndd");
    vt2.clear_dirty();
    CHECK(!vt2.row_dirty(0));
    vt2.scroll_view(1);
    CHECK(vt2.row_dirty(0));
    CHECK(vt2.row_dirty(1));
}

// ---------------------------------------------------------------- 杂项

static void test_osc_and_dcs_ignored() {
    Vt vt(10, 2);
    feed(vt, "a\033]0;some title\007b");
    CHECK_STR(vt.row_text(0), "ab");
    feed(vt, "\033]2;another\033\\c");
    CHECK_STR(vt.row_text(0), "abc");
    feed(vt, "\033P1;2;3z\033\\d");
    CHECK_STR(vt.row_text(0), "abcd");
    // 未结束的 OSC 后面的东西不画出来
    feed(vt, "\033]0;unterminated");
    CHECK_STR(vt.row_text(0), "abcd");
}

// ---------------------------------------------------------------- sixel

static void test_sixel_image_basic() {
    Vt vt(20, 5);
    vt.set_cell_size(8, 16);  // 6px 高的图占 1 行,不用先腾地方
    // raster 声明 4x6;#0 设成纯红;!4~ 画 4 列满 6 位。
    feed(vt, "\033Pq\"1;1;4;6#0;2;100;0;0!4~\033\\");
    CHECK_INT((long)vt.images().size(), 1);
    const term::SixelImage &img = vt.images()[0];
    CHECK_INT(img.w, 4);
    CHECK_INT(img.h, 6);
    CHECK_INT(img.cell_x, 0);
    CHECK_INT(img.abs_line, 0);
    CHECK_INT((long)img.argb.size(), 24);
    CHECK(img.argb[0] == 0xFFFF0000u);
    // 未点亮的像素保持透明(第 2 行只点亮了上半部分?这里全点亮,检查一列即可)
    // 上面的 '~' 是满 6 位,所以整列都不透明。
    CHECK(img.argb[5] == 0xFFFF0000u);
}

static void test_sixel_8bit_dcs() {
    Vt vt(20, 5);
    // 8 位 C1 引出符 0x90 / 终止符 0x9c。
    feed(vt, "\x90q\"1;1;2;6#0;2;0;100;0!2~\x9c");
    CHECK_INT((long)vt.images().size(), 1);
    CHECK(vt.images()[0].w == 2 && vt.images()[0].h == 6);
    CHECK(vt.images()[0].argb[0] == 0xFF00FF00u);  // 纯绿
}

static void test_sixel_only_q_is_sixel() {
    Vt vt(20, 5);
    // DECRQSS:ESC P $ q ... ST,'q' 前面有中间字节 '$',不是 sixel,不该出图。
    feed(vt, "\033P$q\"1;1;4;6#0;2;100;0;0!4~\033\\");
    CHECK_INT((long)vt.images().size(), 0);
    // 非 q 的 final(比如 DECRQSS 的其它形式)也不该出图。
    feed(vt, "\033P1;2;3z\033\\");
    CHECK_INT((long)vt.images().size(), 0);
}

static void test_sixel_anchor_moves_with_content() {
    Vt vt(20, 5);
    vt.set_cell_size(8, 16);  // 图占 1 行,落图时不会先滚动
    feed(vt, "\033[3;5H");  // 光标到第 3 行(0 基为 2)、第 5 列(0 基为 4)
    feed(vt, "\033Pq\"1;1;2;6#0;2;100;0;0!2~\033\\");
    CHECK_INT((long)vt.images().size(), 1);
    CHECK_INT(vt.images()[0].cell_x, 4);
    CHECK_INT(vt.images()[0].abs_line, 2);
}

static void test_sixel_hard_reset_clears_images() {
    Vt vt(20, 5);
    feed(vt, "\033Pq\"1;1;2;6#0;2;100;0;0!2~\033\\");
    CHECK_INT((long)vt.images().size(), 1);
    feed(vt, "\033c");  // RIS
    CHECK_INT((long)vt.images().size(), 0);
}

static void test_sixel_ed3_clears_images() {
    Vt vt(20, 5);
    feed(vt, "\033Pq\"1;1;2;6#0;2;100;0;0!2~\033\\");
    CHECK_INT((long)vt.images().size(), 1);
    feed(vt, "\033[3J");  // 连同回看一起清
    CHECK_INT((long)vt.images().size(), 0);
}

static void test_sixel_alt_screen_kept_until_exit() {
    // 全屏 TUI(yazi 等)跑在备用屏上,图也得画;回到主屏时随备用屏一起丢。
    Vt vt(20, 5);
    vt.set_cell_size(8, 16);
    feed(vt, "\033[?1049h");
    feed(vt, "\033Pq\"1;1;2;2#0;2;100;0;0~~\033\\");
    CHECK_INT((long)vt.images().size(), 1);
    CHECK(vt.images()[0].alt);
    feed(vt, "\033[?1049l");
    CHECK_INT((long)vt.images().size(), 0);
}

static void test_sixel_ed_clears_image() {
    // 清屏(ED 2)必须把图一起清掉,否则 clear 之后图还浮在空屏上。
    Vt vt(20, 5);
    vt.set_cell_size(8, 16);
    feed(vt, "\033Pq\"1;1;2;2#0;2;100;0;0~~\033\\");
    CHECK_INT((long)vt.images().size(), 1);
    feed(vt, "\033[2J");
    CHECK_INT((long)vt.images().size(), 0);
}

static void test_sixel_text_overwrite_drops_image() {
    // 文字写进图占的格子时图留不住(全屏 TUI 就靠写空格擦图)。
    Vt vt(20, 5);
    vt.set_cell_size(8, 16);
    feed(vt, "\033Pq\"1;1;2;2#0;2;100;0;0~~\033\\");
    feed(vt, "\033[1;1Hx");
    CHECK_INT((long)vt.images().size(), 0);
}

static void test_sixel_partial_overwrite_punches_pixels() {
    // 只盖住图的一角:图要留着,被盖住的像素变透明。img2sixel 画完图后 shell 在
    // 收紧后的光标行打印 prompt,不能因此把整张图抹掉。
    Vt vt(20, 5);
    vt.set_cell_size(8, 16);
    std::string big = "\033Pq\"1;1;20;24#0;2;100;0;0";
    for(int band = 0; band < 4; ++band) {
        if(band) big += "-";
        big += "!20~";
    }
    big += "\033\\";
    vt.feed(big.data(), big.size());
    CHECK_INT((long)vt.images().size(), 1);
    CHECK(vt.images()[0].w == 20 && vt.images()[0].h == 24);
    feed(vt, "\033[1;2Hx");
    CHECK_INT((long)vt.images().size(), 1);
    const term::SixelImage &img = vt.images()[0];
    CHECK(img.argb[0] != 0);              // 没盖住的地方还亮着
    CHECK(img.argb[5 * 20 + 8] == 0);     // 被盖住的格子已经透明
}

static void test_csi_16t_reports_cell_size() {
    // yazi 用 XTWINOPS 16 t 算图缩放,不回它就会当成不支持图。
    Vt vt(20, 5);
    vt.set_cell_size(8, 16);
    feed(vt, "\033[16t");
    std::string out;
    CHECK(vt.take_reply(out));
    CHECK_STR(out, "\033[6;16;8t");
}

static void test_apc_swallowed() {
    // Kitty 图形探测是 APC(ESC _ ... ST),不能漏成普通文字。
    Vt vt(40, 5);
    feed(vt, "\033_Gi=31,s=1,v=1,a=q,t=d,f=24;AAAA\033\\X");
    CHECK_STR(vt.row_text(0), "X");
}

static void test_pua_icon_is_single_width() {
    // Nerd Font 图标(U+F120)永远占一格,墨迹再宽也不能变成双宽字。
    Vt vt(20, 5);
    feed(vt, "\xef\x84\xa0X");
    CHECK_STR(vt.row_text(0), "\xef\x84\xa0X");
    CHECK_INT(vt.cursor_x(), 2);
}

static void test_sixel_evicted_when_scrolled_out() {
    Vt vt(20, 3);
    vt.set_cell_size(6, 6);       // 一格 6 像素高,一张 6px 高的图占 1 行
    vt.set_scrollback_limit(2);   // 回看只留 2 行
    feed(vt, "\033Pq\"1;1;6;6#0;2;100;0;0!6~\033\\");
    CHECK_INT((long)vt.images().size(), 1);
    // 连滚 10 行,把锚点挤出保留范围。
    for(int i = 0; i < 10; ++i) feed(vt, "\n");
    CHECK_INT((long)vt.images().size(), 0);
}

static void test_csi_ignore() {
    Vt vt(10, 2);
    feed(vt, "a\033[\x01""5zb");  // 非法字节:整条吞掉
    CHECK_STR(vt.row_text(0), "ab");
}

static void test_csi_resource_limits() {
    Vt vt(10, 2);
    feed(vt, "a");
    std::string s = "\033[";
    for(int i = 0; i < 100; ++i) s += "0;";
    s += "0H";  // 超长参数表,整条丢弃;若被执行光标会跳到 0,0 盖掉 a
    feed(vt, s.c_str());
    feed(vt, "b");
    CHECK_STR(vt.row_text(0), "ab");

    Vt vt2(10, 2);
    feed(vt2, "a");
    std::string t = "\033[";
    for(int i = 0; i < 10; ++i) t += " ";
    t += "H";
    feed(vt2, t.c_str());
    feed(vt2, "b");
    CHECK_STR(vt2.row_text(0), "ab");
}

static void test_unknown_sequences_ignored() {
    Vt vt(10, 2);
    feed(vt, "a\033[99~b\033[?9999hc");
    CHECK_STR(vt.row_text(0), "abc");
}

static void test_row_text_wide_tail() {
    Vt vt(6, 2);
    feed(vt, "中x");
    CHECK_INT((int)vt.row_text(0).size(), 4);  // 中(3 字节) + x
    CHECK_STR(vt.row_text(0), "中x");
}

static void test_display_row_bounds() {
    Vt vt(4, 2);
    CHECK(vt.display_row(-1) == nullptr);
    CHECK(vt.display_row(2) == nullptr);
    CHECK(vt.display_row(0) != nullptr);
    CHECK(vt.display_row(1) != nullptr);
}

int main() {
    // wcwidth 靠 LC_CTYPE 认汉字宽度,不设这个中文就按 1 格算了
    if(!std::setlocale(LC_CTYPE, "C.utf8") && !std::setlocale(LC_CTYPE, "en_US.utf8")) {
        std::printf("warning: no UTF-8 locale, CJK width tests will fail\n");
    }

    test_plain();
    test_crlf();
    test_backspace();
    test_tab();
    test_deferred_wrap();
    test_wrap_flag_cleared();

    test_utf8_latin();
    test_utf8_split();
    test_utf8_invalid();
    test_cjk_width();
    test_cjk_wrap();
    test_cjk_clobber();

    test_sgr_palette();
    test_sgr_bright_and_reset();
    test_sgr_256();
    test_sgr_truecolor();
    test_sgr_empty_resets();
    test_sgr_empty_param();
    test_sgr_attrs();
    test_sgr_extended_attrs();

    test_cup();
    test_cup_home_and_clamp();
    test_cursor_motion();
    test_cha_backtick();
    test_ed_el();
    test_bce();

    test_ich_dch();
    test_ech();
    test_il_dl();
    test_irm();

    test_scroll_full_screen();
    test_scroll_region();
    test_scroll_region_bounds();
    test_su_sd();
    test_reverse_index();
    test_ind_nel();

    test_alt_screen();
    test_alt_no_scrollback();
    test_alt_1047();

    test_scrollback();
    test_scrollback_anchored();
    test_scrollback_cap();
    test_scrollback_limit();
    test_scrollback_limit_while_viewing();
    test_ed3_clears_scrollback();

    test_dsr_cpr();
    test_dsr_status();
    test_da();
    test_cpr_origin_mode();

    test_decckm();
    test_bracketed_paste();
    test_cursor_visibility();
    test_autowrap_off();
    test_lnm();
    test_origin_mode_cup();

    test_dec_graphics();
    test_so_si();

    test_save_restore_esc78();
    test_save_restore_csi_su();
    test_1048();

    test_soft_reset();
    test_hard_reset();

    test_resize();
    test_resize_scrollback();
    test_resize_keeps_scroll_region_sane();

    test_dirty();

    test_osc_and_dcs_ignored();
    test_csi_ignore();
    test_csi_resource_limits();
    test_unknown_sequences_ignored();
    test_row_text_wide_tail();
    test_display_row_bounds();

    test_sixel_image_basic();
    test_sixel_8bit_dcs();
    test_sixel_only_q_is_sixel();
    test_sixel_anchor_moves_with_content();
    test_sixel_hard_reset_clears_images();
    test_sixel_ed3_clears_images();
    test_sixel_alt_screen_kept_until_exit();
    test_sixel_ed_clears_image();
    test_sixel_text_overwrite_drops_image();
    test_sixel_partial_overwrite_punches_pixels();
    test_csi_16t_reports_cell_size();
    test_apc_swallowed();
    test_pua_icon_is_single_width();
    test_sixel_evicted_when_scrolled_out();

    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
