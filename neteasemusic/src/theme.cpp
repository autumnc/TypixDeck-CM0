#include "theme.h"

#include "safe_file.h"
#include "util.h"

#include <cstdlib>

Theme g_theme;

namespace {

// 和 typix-launcher / pjournal 的 app_ui.cpp 一字不差的那张表。顺序也别动 —— 认不出
// 的 id 退回第一条,启动器那边兜底也是 dark。
const ThemeDef k_themes[] = {
    {"dark", "黑底白字", 0x000000, 0xffffff, 0xaaaaaa, 0xffffff, 0x7fb4ff},
    {"light", "白底黑字", 0xffffff, 0x000000, 0x555555, 0x111111, 0x1f4e79},
    {"contrast", "高对比", 0x000000, 0xffffff, 0xc8c8c8, 0xffffff, 0xffffff},
    {"sepia", "纸质 Sepia", 0xf4ecd8, 0x4a3f35, 0x9c8b70, 0x8a6b3f, 0x6b4a24},
    {"solarized_dark", "Solarized 暗", 0x002b36, 0x839496, 0x586e75, 0x268bd2, 0x2aa198},
    {"solarized_light", "Solarized 亮", 0xfdf6e3, 0x657b83, 0x93a1a1, 0x268bd2, 0x268bd2},
    {"gruvbox_dark", "Gruvbox 暗", 0x282828, 0xebdbb2, 0x928374, 0xfe8019, 0x83a598},
    {"gruvbox_light", "Gruvbox 亮", 0xfbf1c7, 0x3c3836, 0x928374, 0xaf3a03, 0x076678},
    {"nord", "Nord", 0x2e3440, 0xd8dee9, 0x6c7a96, 0x88c0d0, 0x81a1c1},
    {"dracula", "Dracula", 0x282a36, 0xf8f8f2, 0x6272a4, 0xbd93f9, 0xff79c6},
};

int g_index = 0;

std::string theme_dir() {
    // 和设备上那套测试脚本一个路子:能指到别处去,不然就落在共享设置里。
    const char *override_dir = getenv("NETEASE_THEME_DIR");
    if(override_dir != nullptr && override_dir[0] != '\0') return override_dir;
    return home_dir() + "/.pjournal-lvgl/settings";
}

std::string trim(const std::string &text) {
    size_t begin = 0;
    while(begin < text.size() && (text[begin] == ' ' || text[begin] == '\t')) begin++;
    size_t end = text.size();
    while(end > begin && (text[end - 1] == '\n' || text[end - 1] == '\r' || text[end - 1] == ' ' ||
                          text[end - 1] == '\t'))
        end--;
    return text.substr(begin, end - begin);
}

}  // namespace

const std::vector<ThemeDef> &theme_table() {
    static const std::vector<ThemeDef> table(std::begin(k_themes), std::end(k_themes));
    return table;
}

const ThemeDef *theme_def(const std::string &id) {
    for(const ThemeDef &t : k_themes)
        if(id == t.id) return &t;
    return &k_themes[0];
}

const ThemeDef &theme_current() { return k_themes[g_index]; }

int theme_index() { return g_index; }

void theme_load() {
    const ThemeDef *def = theme_def(trim(read_whole_file(theme_dir() + "/theme")));
    for(int i = 0; i < (int)(sizeof(k_themes) / sizeof(k_themes[0])); i++) {
        if(&k_themes[i] == def) g_index = i;
    }
    const ThemeDef &t = theme_current();
    g_theme = {lv_color_hex(t.bg),    lv_color_hex(t.fg),    lv_color_hex(t.muted),
               lv_color_hex(t.accent), lv_color_hex(t.heading)};
}

void theme_set_index(int index) {
    const int count = (int)(sizeof(k_themes) / sizeof(k_themes[0]));
    if(index < 0) index = 0;
    if(index >= count) index = count - 1;
    g_index = index;
    const ThemeDef &t = theme_current();
    g_theme = {lv_color_hex(t.bg),    lv_color_hex(t.fg),    lv_color_hex(t.muted),
               lv_color_hex(t.accent), lv_color_hex(t.heading)};
    const std::string dir = theme_dir();
    ensure_dir_path(dir);
    safe_write_file(dir + "/theme", t.id);
}
