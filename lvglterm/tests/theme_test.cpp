// 主题表的测试。只链 src/term_theme.cpp,不碰 LVGL(颜色都是 uint32_t)。
//
//   cmake -S . -B build-host -DLVGLTERM_BUILD_TESTS=ON && cmake --build build-host
//   ./build-host/theme_test
//
// 最要紧的一条是 **typix 的 palette 必须和 term_ui.cpp 里原来那套逐字一样** ——
// 换了主题表不该顺手把老用户的屏幕改了色。

#include "term_theme.h"

#include <cstdio>
#include <set>
#include <string>

using namespace term;

static int g_pass = 0;
static int g_fail = 0;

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

#define CHECK_STR(expr, want)                                                      \
    do {                                                                           \
        const std::string _a = (expr);                                             \
        const std::string _b = (want);                                             \
        if(_a == _b) {                                                             \
            ++g_pass;                                                              \
        } else {                                                                   \
            ++g_fail;                                                              \
            std::printf("FAIL %s:%d  %s == %s   (got \"%s\", want \"%s\")\n",      \
                        __FILE__, __LINE__, #expr, #want, _a.c_str(), _b.c_str()); \
        }                                                                          \
    } while(0)

// term_ui.cpp 里换表之前那套 0xRRGGBB,逐字抄来当契约。
static const uint32_t kTypixPalette[16] = {
    0x101014, 0xcc5555, 0x55aa55, 0xccaa44, 0x5588cc, 0xaa66cc, 0x44aaaa, 0xd0d0d0,
    0x555a66, 0xff6b6b, 0x7fdc7f, 0xffd479, 0x7fb8ff, 0xd29bff, 0x6fdfd6, 0xffffff,
};

static void test_typix_unchanged() {
    // 名字先落到一个变量里:直接 theme_by_id("typix") 的话 GCC 会以为引用绑到了
    // 那个临时的 std::string 上(-Wdangling-reference),其实返回的是表里的静态对象。
    const std::string id = "typix";
    const TermTheme &t = theme_by_id(id);
    CHECK_STR(t.id, "typix");
    for(int i = 0; i < 16; ++i)
        CHECK_INT(t.palette[i], kTypixPalette[i]);
    // 光标 / 浮层那几色也是原来的
    CHECK_INT(t.cursor, 0xd0d0d0);
    CHECK_INT(t.panel_bg, 0x1c1c26);
    CHECK_INT(t.panel_fg, 0xe6e6f0);
    CHECK_INT(t.status, 0xffd479);
    // 开机默认就是它
    CHECK_STR(theme_current().id, "typix");
}

static void test_unknown_id_falls_back() {
    // 配置文件里写了个删掉的主题名:退回第一个,不能变成没有配色。
    size_t n = 0;
    const TermTheme *table = theme_table(n);
    CHECK_STR(theme_by_id("no-such-theme").id, table[0].id);
    CHECK_STR(theme_by_id("").id, table[0].id);
    // 大小写敏感(和配置文件里的写法一致才是对的)
    CHECK_STR(theme_by_id("Typix").id, table[0].id);
}

static void test_table() {
    size_t n = 0;
    const TermTheme *table = theme_table(n);
    CHECK(n >= 7);
    CHECK(table != nullptr);

    std::set<std::string> ids, labels;
    for(size_t i = 0; i < n; ++i) {
        CHECK(table[i].id != nullptr && *table[i].id);
        CHECK(table[i].label != nullptr && *table[i].label);
        ids.insert(table[i].id);
        labels.insert(table[i].label);
        // 16 色都得填上(漏一个就是一块黑)
        for(int c = 0; c < 16; ++c) CHECK(table[i].palette[c] <= 0xffffff);
    }
    // id 和 label 都得能唯一认出来 —— 设置界面靠 id 循环、靠 label 显示
    CHECK_INT(ids.size(), n);
    CHECK_INT(labels.size(), n);
}

static void test_set_index_clamps() {
    size_t n = 0;
    theme_table(n);

    theme_set_index(1);
    CHECK_INT(theme_index(), 1);

    theme_set_index(n + 99);  // 越界夹回第一个
    CHECK_INT(theme_index(), 0);

    theme_set_by_id("nord");
    CHECK_STR(theme_current().id, "nord");
    theme_set_by_id("no-such-theme");
    CHECK_INT(theme_index(), 0);

    theme_set_index(0);  // 别的测试靠这个前提
}

int main() {
    test_table();
    test_typix_unchanged();
    test_unknown_id_falls_back();
    test_set_index_clamps();

    std::printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
