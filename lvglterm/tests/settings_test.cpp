// 设置文件的读写测试。只链 src/term_settings.cpp 加 pjournal 的 safe_file.cpp,
// 不碰 LVGL —— 解析规则(缺键取默认、越界夹取、未知键忽略)在交叉编译之前就定下来。
//
//   cmake -S . -B build-host -DLVGLTERM_BUILD_TESTS=ON && cmake --build build-host
//   ./build-host/settings_test

#include "term_settings.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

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

#define CHECK_STR(expr, want)                                                        \
    do {                                                                             \
        const std::string _a = (expr);                                               \
        const std::string _b = (want);                                               \
        if(_a == _b) {                                                               \
            ++g_pass;                                                                \
        } else {                                                                     \
            ++g_fail;                                                                \
            std::printf("FAIL %s:%d  %s == %s   (got \"%s\", want \"%s\")\n",        \
                        __FILE__, __LINE__, #expr, #want, _a.c_str(), _b.c_str());   \
        }                                                                            \
    } while(0)

static std::string g_dir;

static std::string path_for(const char *name) { return g_dir + "/" + name; }

static void write_file(const std::string &path, const std::string &text) {
    FILE *f = std::fopen(path.c_str(), "wb");
    if(!f) {
        ++g_fail;
        std::printf("FAIL 写不了 %s\n", path.c_str());
        return;
    }
    std::fwrite(text.data(), 1, text.size(), f);
    std::fclose(f);
}

// 文件不存在 = 全部默认值,不算错(首次开机就是这个状态)。
static void test_missing_file_keeps_defaults() {
    term_settings() = TermSettings{};
    CHECK(!settings_load(path_for("does-not-exist")));
    const TermSettings &s = term_settings();
    CHECK_STR(s.font_path, "");
    CHECK_STR(s.font_bold_path, "");
    CHECK_STR(s.font_italic_path, "");
    CHECK_INT(s.font_size, 40);
    CHECK_INT(s.ui_font_size, 0);
    CHECK_STR(s.theme_id, "typix");
    CHECK_INT(s.cursor_style, 0);
    CHECK(s.cursor_blink);
    CHECK_INT(s.scrollback, 1000);
}

static void test_roundtrip() {
    TermSettings &s = term_settings();
    // 路径带空格:值不能被空格切掉(第 4 个字段后面的都算值)。
    s.font_path = "/root/.fonts/Noto Sans Mono.ttf";
    s.font_bold_path = "/root/.fonts/Noto-Bold.ttf";
    s.font_italic_path = "";
    s.font_size = 52;
    s.ui_font_size = 30;
    s.theme_id = "nord";
    s.cursor_style = 2;
    s.cursor_blink = false;
    s.scrollback = 2000;

    CHECK(settings_save(path_for("roundtrip")));

    // 先清干净再读,确认真的是从文件里拿回来的而不是残留。
    s = TermSettings{};
    CHECK(settings_load(path_for("roundtrip")));
    CHECK_STR(s.font_path, "/root/.fonts/Noto Sans Mono.ttf");
    CHECK_STR(s.font_bold_path, "/root/.fonts/Noto-Bold.ttf");
    CHECK_STR(s.font_italic_path, "");
    CHECK_INT(s.font_size, 52);
    CHECK_INT(s.ui_font_size, 30);
    CHECK_STR(s.theme_id, "nord");
    CHECK_INT(s.cursor_style, 2);
    CHECK(!s.cursor_blink);
    CHECK_INT(s.scrollback, 2000);
}

// 文件里只写了一半的键:没写到的必须是默认值,不是上一次 load 的残留。
static void test_partial_file() {
    term_settings().scrollback = 5000;  // 上一轮的残留,读文件时该被冲掉
    write_file(path_for("partial"),
               "# 只改字号\n"
               "\n"
               "font_size=24\r\n"  // CRLF 也认
               "theme=nord\n");
    CHECK(settings_load(path_for("partial")));
    CHECK_INT(term_settings().font_size, 24);
    CHECK_STR(term_settings().theme_id, "nord");
    CHECK_INT(term_settings().scrollback, 1000);
}

// 越界值夹取、未知键忽略、认不出的值退回默认 —— 手写配置文件出错时不该整份作废。
static void test_clamp_and_junk() {
    write_file(path_for("clamp"),
               "font_size=9999\n"
               "scrollback=1\n"
               "ui_font_size=-5\n"
               "cursor_style=underline\n"
               "no_such_key=1\n"
               "=?=\n"
               "font_italic\n");  // 没有等号的行直接跳过
    CHECK(settings_load(path_for("clamp")));
    CHECK_INT(term_settings().font_size, 200);
    CHECK_INT(term_settings().scrollback, 50);
    CHECK_INT(term_settings().ui_font_size, 0);
    CHECK_INT(term_settings().cursor_style, 1);
}

// cursor_style 认词也认数字(文件是给人看的,但手滑写成 1 也该能认)。
static void test_cursor_style_words() {
    write_file(path_for("style_num"), "cursor_style=2\n");
    CHECK(settings_load(path_for("style_num")));
    CHECK_INT(term_settings().cursor_style, 2);

    write_file(path_for("style_junk"), "cursor_style=nonsense\n");
    CHECK(settings_load(path_for("style_junk")));
    CHECK_INT(term_settings().cursor_style, 0);
}

static void test_cursor_blink_forms() {
    write_file(path_for("blink"), "cursor_blink=no\n");
    CHECK(settings_load(path_for("blink")));
    CHECK(!term_settings().cursor_blink);

    write_file(path_for("blink2"), "cursor_blink=true\n");
    CHECK(settings_load(path_for("blink2")));
    CHECK(term_settings().cursor_blink);
}

static void test_config_path() {
    setenv("LVGLTERM_CONFIG", "/tmp/lvglterm-explicit-config", 1);
    CHECK_STR(settings_path(), "/tmp/lvglterm-explicit-config");
    unsetenv("LVGLTERM_CONFIG");
    CHECK(settings_path().find("/.lvglterm/settings") != std::string::npos);
}

int main() {
    // 每次跑用独立目录,免得和上一次的残留(或别的测试)串味。
    g_dir = "/tmp/lvglterm-settings-test-" + std::to_string((long)getpid());
    mkdir(g_dir.c_str(), 0777);

    test_missing_file_keeps_defaults();
    test_roundtrip();
    test_partial_file();
    test_clamp_and_junk();
    test_cursor_style_words();
    test_cursor_blink_forms();
    test_config_path();

    std::printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
