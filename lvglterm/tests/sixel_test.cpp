// 宿主机上的 sixel 解码测试。只链 src/sixel.cpp,不碰 LVGL。
//
//   cmake -S . -B build-host -DLVGLTERM_BUILD_TESTS=ON && cmake --build build-host
//   ./build-host/sixel_test

#include "sixel.h"

#include <cstdio>
#include <cstring>
#include <string>

using term::SixelBitmap;
using term::sixel_decode;

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond)                                                     \
    do {                                                                \
        if(cond) {                                                      \
            ++g_pass;                                                   \
        } else {                                                        \
            ++g_fail;                                                   \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
        }                                                               \
    } while(0)

#define CHECK_INT(expr, want)                                                     \
    do {                                                                          \
        const long _a = (long)(expr);                                             \
        const long _b = (long)(want);                                             \
        if(_a == _b) {                                                            \
            ++g_pass;                                                             \
        } else {                                                                  \
            ++g_fail;                                                             \
            std::printf("FAIL %s:%d  %s == %s   (got %ld, want %ld)\n", __FILE__, \
                        __LINE__, #expr, #want, _a, _b);                          \
        }                                                                         \
    } while(0)

// 解码一段 C 字符串载荷。fg 是当前 SGR 前景色(0 表示没给)。
static bool dec(const char *payload, SixelBitmap &out, size_t max_pixels = 1u << 20,
                uint32_t fg = 0) {
    return sixel_decode(payload, std::strlen(payload), max_pixels, fg, out);
}

static uint32_t at(const SixelBitmap &b, int x, int y) {
    return b.argb[(size_t)y * (size_t)b.w + (size_t)x];
}

// ---------------------------------------------------------------- 基本

static void test_empty() {
    SixelBitmap b;
    CHECK(!dec("", b));
}

static void test_raster_sets_size_and_transparency() {
    // 声明 3x9,只画一列(mask bit1 = 第 2 个像素),其余像素应保持透明。
    SixelBitmap b;
    CHECK(dec("\"1;1;3;9A", b));  // 'A' = 0x41,mask = 2
    CHECK_INT(b.w, 3);
    CHECK_INT(b.h, 9);
    CHECK_INT(at(b, 0, 1), 0xFF000000u);  // 默认调色板 0 号 = 黑,置位不透明
    CHECK_INT(at(b, 0, 0), 0u);           // 未点亮 = 全透明
    CHECK_INT(at(b, 2, 1), 0u);
}

static void test_define_rgb_and_select() {
    SixelBitmap b;
    CHECK(dec("\"1;1;1;6#1;2;0;100;0~", b));  // #1 = 纯绿,'~' = 满 6 位
    CHECK_INT(b.w, 1);
    CHECK_INT(b.h, 6);
    CHECK_INT(at(b, 0, 0), 0xFF00FF00u);
    CHECK_INT(at(b, 0, 5), 0xFF00FF00u);
}

static void test_define_hls() {
    // H=0 度红,L=50,S=100 → 纯红。
    SixelBitmap b;
    CHECK(dec("\"1;1;1;6#2;1;0;50;100~", b));
    CHECK_INT(at(b, 0, 0), 0xFFFF0000u);
}

static void test_repeat() {
    SixelBitmap b;
    CHECK(dec("\"1;1;3;6#0;2;100;0;0!3~", b));  // 3 列满像素
    CHECK_INT(b.w, 3);
    CHECK_INT(b.h, 6);
    CHECK_INT(at(b, 0, 0), 0xFFFF0000u);
    CHECK_INT(at(b, 2, 5), 0xFFFF0000u);
}

static void test_cr_and_nl() {
    // 声明 3x12。'A' 在带 0 列 0;'$' 回车后 'B' 覆盖同一格;'-' 换带到带 1。
    SixelBitmap b;
    CHECK(dec("\"1;1;3;12#0;2;100;0;0A$B-C", b));
    CHECK_INT(b.w, 3);
    CHECK_INT(b.h, 12);
    CHECK_INT(at(b, 0, 1), 0xFFFF0000u);  // 带 0:x0 被 B(mask2)覆盖
    CHECK_INT(at(b, 0, 8), 0xFFFF0000u);  // 带 1(y=6+2):x0 = C(mask 4 → 第 3 位)
}

static void test_zero_mask_advances() {
    // '?' = mask 0:不画,但占一列。所以红块应出现在第 2 列。
    SixelBitmap b;
    CHECK(dec("#0;2;100;0;0?~", b));
    CHECK_INT(b.w, 2);
    CHECK_INT(at(b, 0, 0), 0u);           // 第 1 列没画
    CHECK_INT(at(b, 1, 0), 0xFFFF0000u);  // 第 2 列才是红
}

static void test_max_pixels_rejected() {
    SixelBitmap b;
    // 100x100 = 1 万像素,上限给 1000,应拒。
    CHECK(!dec("\"1;1;100;100~", b, 1000));
}

static void test_no_pixels_is_failure() {
    SixelBitmap b;
    CHECK(!dec("\"1;1;0;0", b));  // 什么都没画
}

static void test_vt340_default_palette() {
    // 没定义过的 1 号色用 VT340 默认表(0,0,205)
    SixelBitmap b;
    CHECK(dec("#1~~", b));
    CHECK_INT(at(b, 0, 0), 0xFF0000CDu);
}

static void test_xterm_high_palette() {
    // 16..255 用 xterm 调色板(16 号是最深的黑)
    SixelBitmap b;
    CHECK(dec("#16~~", b));
    CHECK_INT(at(b, 0, 0), 0xFF000000u);
}

static void test_color_zero_uses_foreground() {
    // 0 号色 = 当前前景色;没给前景就是 VT340 黑
    SixelBitmap b;
    CHECK(dec("#0~~", b, 1u << 20, 0x112233u));
    CHECK_INT(at(b, 0, 0), 0xFF112233u);
    CHECK(dec("#0~~", b));
    CHECK_INT(at(b, 0, 0), 0xFF000000u);
}

static void test_tall_stream_rejected() {
    // 只在左缘点一列、用 '-' 一路往下:行数必须封顶,不能把空 vector 无限撑大。
    std::string payload;
    payload.reserve(17000);
    payload.append(17000, '-');
    payload += "~";
    SixelBitmap b;
    CHECK(!sixel_decode(payload.data(), payload.size(), 4u << 20, 0, b));
}

int main() {
    test_empty();
    test_raster_sets_size_and_transparency();
    test_define_rgb_and_select();
    test_define_hls();
    test_repeat();
    test_cr_and_nl();
    test_zero_mask_advances();
    test_max_pixels_rejected();
    test_no_pixels_is_failure();
    test_tall_stream_rejected();
    test_vt340_default_palette();
    test_xterm_high_palette();
    test_color_zero_uses_foreground();

    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
