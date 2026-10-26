#include "fm_ui.h"

#include "backlight.h"
#include "typix_ime.h"
#include "fm_fs.h"
#include "fm_image.h"
#include "fm_text.h"
#include "fm_video.h"
#include "font_manager.h"
#include "key_codes.h"
#include "safe_file.h"
#include "settings.h"
#include "typix_voice.h"
#include "voice_hold.h"
#include "voice_overlay.h"
#include "wifi_manager.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <functional>
#include <lvgl.h>
#include <net/if.h>
#include <src/misc/lv_text_private.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

// ===========================================================================
// 主题:和 launcher / pjournal 的 app_ui.cpp 是同一张表
// ===========================================================================
// 两边读的是同一份设置(~/.pjournal-lvgl/settings/theme),主题一改要一起变,所以这张表
// 只能抄一份过来。这是本工程唯一刻意重复的东西。

struct Theme {
    lv_color_t bg;
    lv_color_t fg;
    lv_color_t muted;
    lv_color_t accent;
    lv_color_t heading;
};

struct ThemeDef {
    const char *id;
    const char *label;
    uint32_t bg, fg, muted, accent, heading;
};

static const ThemeDef k_themes[] = {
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

static const ThemeDef *theme_def(const std::string &id) {
    for(const ThemeDef &t : k_themes)
        if(id == t.id) return &t;
    return &k_themes[0];
}

static Theme g_theme;
static lv_style_t g_style;
static lv_obj_t *g_root = nullptr;
static lv_obj_t *g_status = nullptr;
static lv_obj_t *g_status_right = nullptr;
static lv_obj_t *g_chrome_right = nullptr;
static lv_font_t *g_ui_font = nullptr;

// 界面字体:和 launcher 共用 ~/.typix-launcher/ui_font_file,在设置页里改。
static std::string g_ui_font_file;

static void apply_theme_values() {
    const ThemeDef &t = *theme_def(g_settings.theme());
    g_theme = {lv_color_hex(t.bg), lv_color_hex(t.fg), lv_color_hex(t.muted),
               lv_color_hex(t.accent), lv_color_hex(t.heading)};
}

// ===========================================================================
// 界面尺寸 / 控件原语
// ===========================================================================
// 与 launcher 同一套规矩:界面里写死的像素值是照 27 号界面字量出来的,字号一改纵向尺寸
// 一律过 ui_px() 按同比例换算。横向不缩放 —— 屏宽是定死的。

static constexpr int k_ui_ref_font = 27;

static int ui_px(int v) {
    if(v == 0 || v == LV_SIZE_CONTENT) return v;
    int n = v * g_settings.ui_font_size();
    return v > 0 ? (n + k_ui_ref_font / 2) / k_ui_ref_font
                 : (n - k_ui_ref_font / 2) / k_ui_ref_font;
}

static int ui_line_h() {
    int lh = lv_font_get_line_height(g_ui_font ? g_ui_font : LV_FONT_DEFAULT);
    return lh < 12 ? 12 : lh;
}

static int text_w(const std::string &s) {
    if(s.empty()) return 0;
    const lv_font_t *f = g_ui_font ? g_ui_font : LV_FONT_DEFAULT;
    return (int)lv_text_get_width(s.c_str(), (uint32_t)s.size(), f, 0);
}

static int screen_w() {
    lv_display_t *disp = lv_display_get_default();
    return disp ? lv_display_get_horizontal_resolution(disp) : 1024;
}

static int screen_h() {
    lv_display_t *disp = lv_display_get_default();
    return disp ? lv_display_get_vertical_resolution(disp) : 768;
}

static lv_obj_t *label_raw(lv_obj_t *parent, const std::string &text, int x, int y,
                           int w = LV_SIZE_CONTENT, int h = LV_SIZE_CONTENT) {
    lv_obj_t *obj = lv_label_create(parent);
    lv_label_set_text(obj, text.c_str());
    lv_label_set_long_mode(obj, LV_LABEL_LONG_WRAP);
    lv_obj_set_pos(obj, x, y);
    if(h != LV_SIZE_CONTENT) {
        int min_h = ui_line_h() + 2;
        if(h < min_h) h = min_h;
    }
    lv_obj_set_size(obj, w, h);
    lv_obj_set_style_text_color(obj, g_theme.fg, 0);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    return obj;
}

static lv_obj_t *box_raw(lv_obj_t *parent, int x, int y, int w, int h, bool selected = false) {
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_style_radius(obj, 0, 0);
    lv_obj_set_style_border_width(obj, selected ? 3 : 1, 0);
    lv_obj_set_style_border_color(obj, g_theme.fg, 0);
    lv_obj_set_style_bg_color(obj, selected ? g_theme.fg : g_theme.bg, 0);
    lv_obj_set_style_text_color(obj, selected ? g_theme.bg : g_theme.fg, 0);
    lv_obj_set_style_pad_all(obj, 4, 0);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    return obj;
}

static void set_status_left(const std::string &left) {
    if(g_status) lv_label_set_text(g_status, left.c_str());
}

static int status_bar_h() {
    int lh = ui_line_h();
    if(lh < 16) lh = 16;
    return lh + 8;
}
static int status_bar_y() { return screen_h() - 4 - status_bar_h(); }
static int chrome_bottom() { return status_bar_y() - 4; }

static void draw_status_bar(const std::string &left = "", const std::string &right = "") {
    int y = status_bar_y();
    int h = status_bar_h();
    g_status = label_raw(g_root, left, 8, y, 1000, h);
    lv_label_set_long_mode(g_status, LV_LABEL_LONG_DOT);
    lv_obj_set_style_border_width(g_status, 1, LV_PART_MAIN);
    lv_obj_set_style_border_side(g_status, LV_BORDER_SIDE_TOP, LV_PART_MAIN);
    lv_obj_set_style_pad_top(g_status, 4, 0);
    g_status_right = nullptr;
    if(!right.empty()) {
        g_status_right = label_raw(g_root, right, 8, y, 1000, h);
        lv_obj_set_style_text_align(g_status_right, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_style_pad_top(g_status_right, 4, 0);
        lv_label_set_long_mode(g_status_right, LV_LABEL_LONG_DOT);
    }
}

// 标题 / 右上角补充信息 / 分隔线:三页共用。
static int title_h() { return ui_px(34); }
static int title_y() { return ui_px(12); }
static int title_line_y() { return title_y() + title_h() + ui_px(8); }
static int body_top() { return title_line_y() + ui_px(18); }

static void draw_chrome(const std::string &title, const std::string &right = "") {
    int right_w = 0;
    if(!right.empty()) {
        right_w = text_w(right) + ui_px(16);
        if(right_w > screen_w() / 2) right_w = screen_w() / 2;
    }
    int left_w = screen_w() - ui_px(48) - right_w;
    if(left_w < ui_px(120)) left_w = ui_px(120);

    lv_obj_t *t = label_raw(g_root, title, ui_px(24), title_y(), left_w, title_h());
    lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_color(t, g_theme.heading, 0);

    g_chrome_right = nullptr;
    if(!right.empty()) {
        g_chrome_right = label_raw(g_root, right, screen_w() - ui_px(24) - right_w, title_y(),
                                   right_w, title_h());
        lv_obj_set_style_text_align(g_chrome_right, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_style_text_color(g_chrome_right, g_theme.muted, 0);
        lv_label_set_long_mode(g_chrome_right, LV_LABEL_LONG_DOT);
    }

    lv_obj_t *sep = lv_obj_create(g_root);
    lv_obj_remove_style_all(sep);
    lv_obj_set_pos(sep, ui_px(24), title_line_y());
    lv_obj_set_size(sep, screen_w() - ui_px(48), 1);
    lv_obj_set_style_bg_color(sep, g_theme.fg, 0);
    lv_obj_set_style_bg_opa(sep, LV_OPA_40, 0);
}

// ===========================================================================
// 状态栏右侧:时间 / WiFi / 电池(与 launcher 逐字一致)
// ===========================================================================

static std::string trim_copy(std::string s) {
    while(!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t'))
        s.pop_back();
    size_t start = 0;
    while(start < s.size() && (s[start] == ' ' || s[start] == '\t' || s[start] == '\n' || s[start] == '\r'))
        ++start;
    return start ? s.substr(start) : s;
}

static const char *k_bat_level[10] = {
    "\xef\x9c\x8b", "\xef\x9c\x8a", "\xef\x9c\x89", "\xef\x9c\x88", "\xef\x9c\x87",
    "\xef\x9c\x86", "\xef\x9c\x85", "\xef\x9c\x84", "\xef\x9c\x83", "\xef\x9c\x82",
};

static std::string battery_percent_label() {
    static std::string cache;
    static uint32_t next_ms = 0;
    uint32_t now = lv_tick_get();
    if(!cache.empty() && (int32_t)(now - next_ms) < 0) return cache;

    const char *base = "/sys/class/power_supply";
    DIR *d = opendir(base);
    if(!d) return cache = std::string(k_bat_level[0]) + "\xef\x9c\x80--%";
    std::string cap, status;
    dirent *de = nullptr;
    while((de = readdir(d)) != nullptr) {
        std::string name = de->d_name;
        if(name == "." || name == "..") continue;
        std::string dir = std::string(base) + "/" + name;
        std::string c = trim_copy(read_whole_file(dir + "/capacity"));
        if(c.empty()) continue;
        std::string type = trim_copy(read_whole_file(dir + "/type"));
        if(type == "Mains" || type == "USB" || type == "USB_C") continue;
        cap = c;
        status = trim_copy(read_whole_file(dir + "/status"));
        if(type == "Battery") break;
    }
    closedir(d);
    int pct = cap.empty() ? -1 : atoi(cap.c_str());
    int level = pct < 0 ? 0 : (pct - 5) / 10;
    if(level < 0) level = 0;
    if(level > 9) level = 9;
    const char *sign = status == "Charging" ? "\xef\x9c\x81" : "\xef\x9c\x80";
    cache = (pct < 0 ? std::string(k_bat_level[0]) : std::string(k_bat_level[level])) + sign +
            (pct < 0 ? "--" : std::to_string(pct)) + "%";
    next_ms = now + 30000;
    return cache;
}

static std::string wifi_status_label() {
    static std::string cache;
    static uint32_t next_ms = 0;
    uint32_t now = lv_tick_get();
    if(!cache.empty() && (int32_t)(now - next_ms) < 0) return cache;

    std::string sys = "/sys/class/net/" + g_settings.wlan_interface();
    struct stat st {};
    bool link_up = false;
    if(stat(sys.c_str(), &st) == 0) {
        std::string flags = trim_copy(read_whole_file(sys + "/flags"));
        link_up = (strtoul(flags.c_str(), nullptr, 0) & IFF_UP) != 0;
    }
    if(!link_up) cache = "\xe3\x88\xb9";
    else if(g_wifi.status().connected) cache = "\xe3\x88\xb7";
    else cache = "\xef\x87\xab";
    next_ms = now + 5000;
    return cache;
}

static std::string clock_label() {
    time_t now = time(nullptr);
    tm local {};
    localtime_r(&now, &local);
    char buf[48];
    strftime(buf, sizeof(buf), "%H:%M", &local);
    return buf;
}

static std::string main_status_text() {
    return clock_label() + " " + wifi_status_label() + " " + battery_percent_label();
}

// ===========================================================================
// 字体
// ===========================================================================

static const char *k_ui_font_name = "Go-LavaPropo-NF-R.ttf";

static std::string ui_font_path() {
    // 设置里挑的那支优先。不支持中文的一律不接受 —— 整个界面都是中文,装上去就是满屏
    // 豆腐,不如退回默认。
    if(!g_ui_font_file.empty() && g_fonts.supports_cjk(g_ui_font_file)) return g_ui_font_file;
    const char *home = getenv("HOME");
    if(home && *home) {
        std::string p = std::string(home) + "/.fonts/" + k_ui_font_name;
        if(g_fonts.supports_cjk(p)) return p;
    }
    for(const auto &f : g_fonts.fonts())
        if(f.name == k_ui_font_name) return f.path;
    return std::string();
}

static void load_fonts() {
    std::string path = ui_font_path();
    if(!g_fonts.supports_cjk(path)) path = g_fonts.default_font_path();
    g_ui_font = g_fonts.load(path, g_settings.ui_font_size());
}

static void apply_style() {
    lv_style_reset(&g_style);
    lv_style_init(&g_style);
    lv_style_set_bg_color(&g_style, g_theme.bg);
    lv_style_set_bg_opa(&g_style, LV_OPA_COVER);
    lv_style_set_text_color(&g_style, g_theme.fg);
    if(g_ui_font) lv_style_set_text_font(&g_style, g_ui_font);
    lv_obj_add_style(g_root, &g_style, 0);
}

// ===========================================================================
// launcher 的独有设置(~/.typix-launcher/):界面字体从这个键读
// ===========================================================================

static std::string launcher_state_dir() {
    return home_dir() + "/.typix-launcher";
}

static std::string launcher_state_read(const char *name) {
    FILE *f = fopen((launcher_state_dir() + "/" + name).c_str(), "rb");
    if(!f) return std::string();
    std::string out;
    char buf[256];
    size_t n = 0;
    while((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
    fclose(f);
    while(!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return out;
}

static void launcher_state_write(const char *name, const std::string &value) {
    const std::string dir = launcher_state_dir();
    mkdir(dir.c_str(), 0755);
    std::string path = dir + "/" + name;
    int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if(fd < 0) return;
    if(!value.empty()) {
        ssize_t n = write(fd, value.data(), value.size());
        (void)n;
    }
    fsync(fd);
    close(fd);
}

// ===========================================================================
// 状态
// ===========================================================================

enum class Screen { Browser, Viewer, Settings };
enum class ViewKind { None, Text, Image, Video };
enum class Confirm { None, Delete };

static bool g_quit_requested = false;

static Screen g_screen = Screen::Browser;
static ViewKind g_view = ViewKind::None;

static std::string g_dir;               // 当前目录(绝对路径)
static std::vector<FsEntry> g_all;      // 目录里的全部条目
static std::vector<int> g_rows;         // 过滤之后的下标,指向 g_all
static int g_sel = 0;
static int g_scroll = 0;
static bool g_show_hidden = false;
static std::string g_filter;

static std::string g_message;
static uint32_t g_message_until = 0;

// 文本查看器
static TextDoc g_doc;
static int g_text_top = 0;
static int g_text_xoff = 0;             // 横向滚过的字符数(不是字节)

// 图片查看器
static FmImage g_img;
static lv_image_dsc_t g_img_dsc {};
static bool g_img_dsc_valid = false;
static int g_img_zoom = 100;            // 相对「适应窗口」的百分比
static int g_img_ox = 0, g_img_oy = 0;

// 视频播放器
static VideoPlayer g_video;
static std::vector<uint16_t> g_video_buf;
static lv_obj_t *g_canvas = nullptr;
static bool g_video_ended = false;

static void render();
static void reload_dir();
static void refresh_status_left();
static int visible_rows();

// 横向滚动要按「字符」跳,不能按字节 —— UTF-8 里切半个字会画出乱码。
static size_t utf8_advance(const std::string &s, size_t i) {
    unsigned char c = (unsigned char)s[i];
    size_t n = 1;
    if(c >= 0xF0) n = 4;
    else if(c >= 0xE0) n = 3;
    else if(c >= 0xC0) n = 2;
    if(i + n > s.size()) n = s.size() - i;
    return i + n;
}

static std::string utf8_skip(const std::string &s, int chars) {
    size_t i = 0;
    while(chars-- > 0 && i < s.size()) i = utf8_advance(s, i);
    return s.substr(i);
}

static void toast(const std::string &msg) {
    if(msg.empty()) return;
    g_message = msg;
    g_message_until = lv_tick_get() + 4000;
    refresh_status_left();
}

// ===========================================================================
// 浮层:背光提示(与 launcher / pjournal 逐字一致)
// ===========================================================================

static const int kBacklightLevels[] = {5, 10, 20, 30, 40, 50, 60, 70, 80, 90, 100};
static constexpr int kBacklightLevelCount =
    (int)(sizeof(kBacklightLevels) / sizeof(kBacklightLevels[0]));

static lv_obj_t *g_bl_osd = nullptr;
static lv_obj_t *g_bl_osd_fill = nullptr;
static lv_obj_t *g_bl_osd_pct = nullptr;
static uint32_t g_bl_osd_until = 0;
static int g_bl_osd_track_w = 0;
static int g_bl_osd_bar_h = 0;

static int backlight_display_percent() {
    int pct = g_settings.backlight_percent();
    if(pct > 0) return pct;
    int cur = backlight_current_percent();
    return cur > 0 ? cur : 100;
}

static int backlight_level_index() {
    int cur = backlight_display_percent();
    int best = 0;
    for(int i = 0; i < kBacklightLevelCount; ++i) {
        int a = kBacklightLevels[i] - cur, b = kBacklightLevels[best] - cur;
        if(a < 0) a = -a;
        if(b < 0) b = -b;
        if(a < b) best = i;
    }
    return best;
}

static void backlight_osd_apply(int idx) {
    if(idx < 0) idx = 0;
    if(idx >= kBacklightLevelCount) idx = kBacklightLevelCount - 1;
    if(g_settings.backlight_percent() == kBacklightLevels[idx]) return;
    g_settings.set("backlight", std::to_string(kBacklightLevels[idx]));
    backlight_set_percent(kBacklightLevels[idx]);
}

static constexpr uint32_t kBacklightOsdMs = 1600;

static void backlight_osd_hide() {
    g_bl_osd_until = 0;
    if(g_bl_osd) {
        lv_obj_delete(g_bl_osd);
        g_bl_osd = nullptr;
    }
    g_bl_osd_fill = nullptr;
    g_bl_osd_pct = nullptr;
}

static void draw_backlight_osd() {
    if(g_bl_osd) {
        lv_obj_delete(g_bl_osd);
        g_bl_osd = nullptr;
    }
    g_bl_osd_fill = nullptr;
    g_bl_osd_pct = nullptr;

    int w = ui_px(300);
    if(w < 240) w = 240;
    if(w > screen_w() - ui_px(40)) w = screen_w() - ui_px(40);
    int pad = ui_px(12);
    int lh = ui_line_h();
    int title_h = lh + 2;
    int bar_h = ui_px(16);
    if(bar_h < 8) bar_h = 8;
    int gap = ui_px(10);
    int h = pad * 2 + title_h + gap + bar_h + 8;

    int x = (screen_w() - w) / 2;
    int y = chrome_bottom() - h - ui_px(24);
    if(y < ui_px(8)) y = ui_px(8);

    lv_obj_t *osd = box_raw(g_root, x, y, w, h, false);
    lv_obj_set_style_bg_color(osd, g_theme.bg, 0);
    lv_obj_set_style_border_width(osd, 2, 0);

    label_raw(osd, "背光", pad, pad, w - pad * 2 - 8, title_h);
    g_bl_osd_pct = label_raw(osd, "", pad, pad, w - pad * 2 - 8, title_h);
    lv_obj_set_style_text_align(g_bl_osd_pct, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_color(g_bl_osd_pct, g_theme.muted, 0);

    int bar_y = pad + title_h + gap;
    int bar_w = w - pad * 2 - 8;
    box_raw(osd, pad, bar_y, bar_w, bar_h, false);
    g_bl_osd_track_w = bar_w - 2;
    g_bl_osd_bar_h = bar_h - 2;
    g_bl_osd_fill = box_raw(osd, pad + 1, bar_y + 1, 1, g_bl_osd_bar_h, false);
    lv_obj_set_style_bg_color(g_bl_osd_fill, g_theme.accent, 0);
    lv_obj_set_style_border_width(g_bl_osd_fill, 0, 0);

    lv_obj_move_foreground(osd);
    g_bl_osd = osd;

    int pct = backlight_display_percent();
    int fill = g_bl_osd_track_w * pct / 100;
    if(fill < 1) fill = 1;
    lv_obj_set_width(g_bl_osd_fill, fill);
    lv_label_set_text(g_bl_osd_pct, (std::to_string(pct) + "%").c_str());
    g_bl_osd_until = lv_tick_get() + kBacklightOsdMs;
}

static void backlight_osd_step(int dir) {
    int idx = backlight_level_index() + (dir > 0 ? 1 : -1);
    backlight_osd_apply(idx);
    draw_backlight_osd();
}

// ===========================================================================
// 浮层:电源菜单(顶排 ✕ 长按),与 launcher 同一套交互
// ===========================================================================

struct DlgLine {
    std::string text;
    bool muted;
};

static lv_obj_t *dialog_box(const std::vector<DlgLine> &lines) {
    int w = ui_px(400);
    if(w < 400) w = 400;
    if(w > screen_w() - ui_px(40)) w = screen_w() - ui_px(40);
    int lh = ui_line_h();
    int gap = ui_px(6);
    int pad = ui_px(10);
    int h = pad * 2 + (int)lines.size() * (lh + gap);
    lv_obj_t *dlg = box_raw(g_root, (screen_w() - w) / 2, (chrome_bottom() - h) / 2, w, h, false);
    lv_obj_set_style_bg_color(dlg, g_theme.bg, 0);
    lv_obj_set_style_border_width(dlg, 2, 0);
    for(size_t i = 0; i < lines.size(); ++i) {
        lv_obj_t *t = label_raw(dlg, lines[i].text, ui_px(8), pad + (int)i * (lh + gap),
                                w - ui_px(16), lh + 2);
        lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
        if(lines[i].muted) lv_obj_set_style_text_color(t, g_theme.muted, 0);
    }
    lv_obj_move_foreground(dlg);
    return dlg;
}

static const char *kPowerItems[] = {"重启", "关机"};
static constexpr int kPowerItemCount = 2;

static lv_obj_t *g_power_dlg = nullptr;
static int g_power_stage = 0;
static int g_power_sel = 0;

static void power_dialog_close() {
    g_power_stage = 0;
    if(g_power_dlg) {
        lv_obj_delete(g_power_dlg);
        g_power_dlg = nullptr;
    }
}

static void draw_power_menu() {
    if(g_power_dlg) {
        lv_obj_delete(g_power_dlg);
        g_power_dlg = nullptr;
    }
    if(g_power_stage == 2) {
        g_power_dlg = dialog_box({{"确定" + std::string(kPowerItems[g_power_sel]) + "?", false},
                                  {"Enter 执行", false},
                                  {"Esc 返回", true}});
        return;
    }
    int w = ui_px(400);
    if(w < 400) w = 400;
    if(w > screen_w() - ui_px(40)) w = screen_w() - ui_px(40);
    int pad = ui_px(12);
    int gap = ui_px(6);
    int lh = ui_line_h();
    int th = lh + 2;
    int row_h = lh + ui_px(4);
    int hint_h = th * 2;
    int inner_w = w - pad * 2 - 8;
    int h = pad * 2 + th + gap + kPowerItemCount * row_h + gap + hint_h + 8;
    int x = (screen_w() - w) / 2;
    int y = (chrome_bottom() - h) / 2;

    lv_obj_t *dlg = box_raw(g_root, x, y, w, h, false);
    lv_obj_set_style_bg_color(dlg, g_theme.bg, 0);
    lv_obj_set_style_border_width(dlg, 2, 0);
    lv_obj_t *title = label_raw(dlg, "电源", pad, pad, inner_w, th);
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);

    int ry = pad + th + gap;
    for(int i = 0; i < kPowerItemCount; ++i, ry += row_h) {
        lv_obj_t *row = box_raw(dlg, pad, ry, inner_w, row_h, i == g_power_sel);
        lv_obj_t *txt = label_raw(row, kPowerItems[i], ui_px(10), ui_px(2),
                                  inner_w - ui_px(20) - 8, lh + 2);
        lv_obj_set_style_text_color(txt, i == g_power_sel ? g_theme.bg : g_theme.fg, 0);
    }
    lv_obj_t *hint = label_raw(dlg, "↑↓ 选择\nEnter 确定 · Esc 取消", pad, ry, inner_w, hint_h);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(hint, g_theme.muted, 0);

    lv_obj_move_foreground(dlg);
    g_power_dlg = dlg;
}

static void power_execute() {
    int sel = g_power_sel;
    g_power_stage = 0;
    sync();
    system(sel == 0 ? "sudo -n /usr/bin/reboot 2>/dev/null || reboot"
                    : "sudo -n /usr/bin/poweroff 2>/dev/null || poweroff");
}

static void power_menu_key(int key) {
    if(key == KEY_POWER) { power_dialog_close(); return; }
    if(g_power_stage == 2) {
        if(key == '\n' || key == '\r') { power_execute(); return; }
        if(key == 27 || key == 'q' || key == 'Q') {
            g_power_stage = 1;
            draw_power_menu();
        }
        return;
    }
    if(key == 27 || key == 'q' || key == 'Q') { power_dialog_close(); return; }
    if(key == KEY_DOWN || key == 'j') {
        g_power_sel = (g_power_sel + 1) % kPowerItemCount;
        draw_power_menu();
        return;
    }
    if(key == KEY_UP || key == 'k') {
        g_power_sel = (g_power_sel + kPowerItemCount - 1) % kPowerItemCount;
        draw_power_menu();
        return;
    }
    if(key == '\n' || key == '\r' || key == KEY_RIGHT) {
        g_power_stage = 2;
        draw_power_menu();
    }
}

static void power_menu_begin() {
    backlight_osd_hide();
    g_power_stage = 1;
    g_power_sel = 0;
    draw_power_menu();
}

// ===========================================================================
// 浮层:确认框(删除)
// ===========================================================================

static Confirm g_confirm_kind = Confirm::None;
static lv_obj_t *g_confirm_dlg = nullptr;
static std::function<void()> g_confirm_action;
static std::string g_confirm_what;

static void confirm_close() {
    g_confirm_kind = Confirm::None;
    g_confirm_action = nullptr;
    if(g_confirm_dlg) {
        lv_obj_delete(g_confirm_dlg);
        g_confirm_dlg = nullptr;
    }
}

static void confirm_begin(const std::string &what, std::function<void()> action) {
    backlight_osd_hide();
    g_confirm_kind = Confirm::Delete;
    g_confirm_what = what;
    g_confirm_action = std::move(action);
    g_confirm_dlg = dialog_box({{"删除 " + what + " ?", false},
                                {"Enter 删除 · Esc 取消", true}});
}

static void confirm_key(int key) {
    bool yes = (key == '\n' || key == '\r' || key == 'y' || key == 'Y');
    bool no = (key == 27 || key == 'n' || key == 'N' || key == 'q' || key == 'Q');
    if(yes) {
        auto fn = g_confirm_action;
        g_confirm_kind = Confirm::None;
        g_confirm_action = nullptr;
        if(g_confirm_dlg) {
            lv_obj_delete(g_confirm_dlg);
            g_confirm_dlg = nullptr;
        }
        if(fn) fn();
        return;
    }
    if(no) confirm_close();
}

// ===========================================================================
// 浮层:文本输入(新建 / 重命名 / 过滤)+ fcitx5 候选条
// ===========================================================================

static bool g_prompt_open = false;
static lv_obj_t *g_prompt_dlg = nullptr;
static lv_obj_t *g_prompt_ta = nullptr;
static std::function<void(const std::string &)> g_prompt_submit;

static lv_obj_t *g_ime_bar = nullptr;
static lv_obj_t *g_ime_head = nullptr;
static lv_obj_t *g_ime_cands = nullptr;
static lv_obj_t *g_ime_rule = nullptr;

static const lv_font_t *ime_font() { return g_ui_font ? g_ui_font : LV_FONT_DEFAULT; }

static int ime_measure_width(const char *text) {
    if(!text) return 0;
    return (int)lv_text_get_width(text, (uint32_t)strlen(text), ime_font(), 0);
}

static constexpr int kImePad = 4;
static constexpr int kImeRuleGap = 2;
static constexpr int kImeRuleH = 1;

static int ime_line_h() {
    int lh = lv_font_get_line_height(ime_font());
    return lh < 12 ? 12 : lh;
}

static int ime_bar_h() { return kImePad * 2 + ime_line_h() + kImeRuleGap * 2 + kImeRuleH + ime_line_h(); }

static void create_ime_bar() {
    if(g_ime_bar) return;
    int h = ime_bar_h();
    g_ime_bar = box_raw(g_root, 8, chrome_bottom() - h, 120, h);
    lv_obj_set_style_pad_all(g_ime_bar, kImePad, 0);
    lv_obj_add_flag(g_ime_bar, LV_OBJ_FLAG_HIDDEN);

    g_ime_head = lv_label_create(g_ime_bar);
    g_ime_cands = lv_label_create(g_ime_bar);
    for(lv_obj_t *l : {g_ime_head, g_ime_cands}) {
        lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_color(l, g_theme.fg, 0);
        lv_obj_set_style_text_font(l, ime_font(), 0);
        lv_obj_set_style_text_letter_space(l, 0, 0);
        lv_obj_set_style_text_line_space(l, 0, 0);
        lv_obj_set_style_pad_all(l, 0, 0);
        lv_obj_remove_flag(l, LV_OBJ_FLAG_SCROLLABLE);
    }

    g_ime_rule = lv_obj_create(g_ime_bar);
    lv_obj_set_style_radius(g_ime_rule, 0, 0);
    lv_obj_set_style_border_width(g_ime_rule, 0, 0);
    lv_obj_set_style_pad_all(g_ime_rule, 0, 0);
    lv_obj_set_style_bg_color(g_ime_rule, g_theme.fg, 0);
    lv_obj_set_style_bg_opa(g_ime_rule, LV_OPA_COVER, 0);
    lv_obj_remove_flag(g_ime_rule, LV_OBJ_FLAG_SCROLLABLE);
}

static void destroy_ime_bar() {
    if(g_ime_bar) {
        lv_obj_delete(g_ime_bar);
        g_ime_bar = nullptr;
    }
    g_ime_head = nullptr;
    g_ime_cands = nullptr;
    g_ime_rule = nullptr;
}

// 贴着输入框的那条边摆:下面放得下就贴在框下沿,放不下整条翻到框上面。
static void update_ime_bar() {
    if(!g_prompt_open) return;
    create_ime_bar();
    if(!g_ime_bar) return;
    if(!typix_ime().active() || !typix_ime().composing()) {
        lv_obj_add_flag(g_ime_bar, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_clear_flag(g_ime_bar, LV_OBJ_FLAG_HIDDEN);

    TypixIme &ime = typix_ime();
    ime.set_display_width(0);

    std::string head = ime.composition();
    const auto &c = ime.candidates();
    int hi = ime.highlight_index();
    std::string s;
    for(size_t i = 0; i < c.size(); ++i) {
        std::string part = std::to_string((int)i + 1) + "." + c[i];
        if((int)i == hi) part = "[" + part + "]";
        if(!s.empty()) s += " ";
        s += part;
    }

    int max_w = screen_w() - 16;
    int box_w = (text_w(head) > text_w(s) ? text_w(head) : text_w(s)) + kImePad * 2 + 2;
    if(box_w < 160) box_w = 160;
    if(box_w > max_w) box_w = max_w;

    lv_area_t a {};
    int x = 8, y = chrome_bottom() - ime_bar_h();
    if(g_prompt_dlg) {
        lv_obj_get_coords(g_prompt_dlg, &a);
        x = a.x1;
        int below = a.y2 + 1 + ui_px(6);
        if(below + ime_bar_h() <= chrome_bottom()) y = below;
        else y = a.y1 - ime_bar_h() - ui_px(6);
        if(y < 8) y = 8;
    }
    if(x + box_w > screen_w() - 8) x = screen_w() - 8 - box_w;
    if(x < 8) x = 8;

    lv_label_set_text(g_ime_head, head.c_str());
    lv_label_set_text(g_ime_cands, s.c_str());
    int lh = ime_line_h();
    lv_obj_set_pos(g_ime_head, 0, 0);
    lv_obj_set_size(g_ime_head, box_w - kImePad * 2 - 2, lh);
    int ry = lh + kImeRuleGap;
    lv_obj_set_pos(g_ime_rule, 0, ry);
    lv_obj_set_size(g_ime_rule, box_w - kImePad * 2 - 2, kImeRuleH);
    lv_obj_set_pos(g_ime_cands, 0, ry + kImeRuleH + kImeRuleGap);
    lv_obj_set_size(g_ime_cands, box_w - kImePad * 2 - 2, lh);

    lv_obj_set_pos(g_ime_bar, x, y);
    lv_obj_set_size(g_ime_bar, box_w, ime_bar_h());
    lv_obj_move_foreground(g_ime_bar);
}

static void prompt_close() {
    if(g_ime_bar) destroy_ime_bar();
    if(g_prompt_dlg) {
        lv_obj_delete(g_prompt_dlg);
        g_prompt_dlg = nullptr;
    }
    g_prompt_ta = nullptr;
    g_prompt_open = false;
    typix_ime().set_active(false);
}

static void prompt_finish(bool submit) {
    if(!g_prompt_open) return;
    std::string text = g_prompt_ta ? lv_textarea_get_text(g_prompt_ta) : "";
    std::function<void(const std::string &)> fn = g_prompt_submit;
    g_prompt_submit = nullptr;
    prompt_close();
    if(submit && fn) fn(text);
    else render();
}

static void prompt_begin(const std::string &title, const std::string &initial,
                         std::function<void(const std::string &)> submit) {
    if(g_prompt_open) prompt_close();
    backlight_osd_hide();

    int w = ui_px(560);
    if(w < 400) w = 400;
    if(w > screen_w() - ui_px(40)) w = screen_w() - ui_px(40);
    int pad = ui_px(12);
    int lh = ui_line_h();
    int th = lh + 2;
    int input_h = lh + ui_px(14);
    int gap = ui_px(8);
    int h = pad * 2 + th + gap + input_h + ui_px(8);
    int x = (screen_w() - w) / 2;
    int y = (chrome_bottom() - h) / 2 - ui_px(40);
    if(y < ui_px(8)) y = ui_px(8);

    g_prompt_dlg = box_raw(g_root, x, y, w, h, false);
    lv_obj_set_style_bg_color(g_prompt_dlg, g_theme.bg, 0);
    lv_obj_set_style_border_width(g_prompt_dlg, 2, 0);

    lv_obj_t *t = label_raw(g_prompt_dlg, title, pad, pad, w - pad * 2 - 8, th);
    lv_obj_set_style_text_color(t, g_theme.muted, 0);

    lv_obj_t *ta = lv_textarea_create(g_prompt_dlg);
    lv_textarea_set_one_line(ta, true);
    lv_textarea_set_text(ta, initial.c_str());
    lv_textarea_set_cursor_pos(ta, LV_TEXTAREA_CURSOR_LAST);
    lv_obj_set_pos(ta, pad, pad + th + gap);
    lv_obj_set_size(ta, w - pad * 2 - 8, input_h);
    lv_obj_set_style_radius(ta, 0, 0);
    lv_obj_set_style_border_width(ta, 2, 0);
    lv_obj_set_style_border_color(ta, g_theme.fg, 0);
    lv_obj_set_style_bg_color(ta, g_theme.bg, 0);
    lv_obj_set_style_bg_opa(ta, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(ta, g_theme.fg, 0);
    lv_obj_set_style_outline_width(ta, 0, 0);
    lv_obj_set_style_pad_all(ta, ui_px(4), 0);
    lv_obj_set_style_bg_color(ta, g_theme.accent, LV_PART_CURSOR);
    lv_obj_set_style_bg_opa(ta, LV_OPA_COVER, LV_PART_CURSOR);
    lv_obj_add_state(ta, LV_STATE_FOCUSED);
    if(g_ui_font) lv_obj_set_style_text_font(ta, g_ui_font, 0);

    g_prompt_ta = ta;
    g_prompt_submit = std::move(submit);
    g_prompt_open = true;

    lv_obj_move_foreground(g_prompt_dlg);
    update_ime_bar();
}

// 输入法先吃;吃完再走光标/删除/可打印字符。返回 true 表示这个键已经用掉了。
static bool ime_key(int key) {
    if(!g_prompt_ta) return false;
    if(key == KEY_IME_TOGGLE) {
        typix_ime().toggle();
        update_ime_bar();
        return true;
    }
    std::string out;
    if(typix_ime().handle_key(key, out)) {
        if(!out.empty()) lv_textarea_add_text(g_prompt_ta, out.c_str());
        update_ime_bar();
        return true;
    }
    return false;
}

static bool plain_text_key(int key) {
    lv_obj_t *ta = g_prompt_ta;
    if(!ta) return false;
    if(key == KEY_LEFT) { lv_textarea_cursor_left(ta); return true; }
    if(key == KEY_RIGHT) { lv_textarea_cursor_right(ta); return true; }
    if(key == KEY_HOME) { lv_textarea_set_cursor_pos(ta, 0); return true; }
    if(key == KEY_END) { lv_textarea_set_cursor_pos(ta, LV_TEXTAREA_CURSOR_LAST); return true; }
    if(key == 8) { lv_textarea_delete_char(ta); return true; }
    if(key == 127) { lv_textarea_delete_char_forward(ta); return true; }
    if(key >= 32 && key < 127) {
        lv_textarea_add_char(ta, (uint32_t)key);
        return true;
    }
    return false;
}

static void prompt_key(int key) {
    if(key == 27) { prompt_finish(false); return; }
    if(ime_key(key)) return;
    if(key == '\n' || key == '\r') { prompt_finish(true); return; }
    if(plain_text_key(key)) return;
}

// ===========================================================================
// 设置页 + 选项浮层
// ===========================================================================

struct SetItem {
    const char *key;
    const char *label;
};

static const SetItem k_set_items[] = {
    {"font", "界面字体"},
    {"size", "界面字号"},
    {"theme", "主题"},
    {"hidden", "隐藏文件"},
};
static constexpr int k_set_item_count = (int)(sizeof(k_set_items) / sizeof(k_set_items[0]));

static int g_set_sel = 0;

static bool g_pick_open = false;
static int g_pick_sel = 0;
static std::string g_pick_key, g_pick_title, g_pick_orig;
static std::vector<std::pair<std::string, std::string>> g_pick_opts;
static lv_obj_t *g_pick_dlg = nullptr;

static std::string base_name(const std::string &path) {
    size_t slash = path.rfind('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

static std::string setting_display(const std::string &key) {
    if(key == "font") {
        std::string p = ui_font_path();
        return p.empty() ? "(找不到字体)" : base_name(p);
    }
    if(key == "size") return std::to_string(g_settings.ui_font_size());
    if(key == "theme") return theme_def(g_settings.theme())->label;
    if(key == "hidden") return g_show_hidden ? "显示" : "不显示";
    return std::string();
}

static std::string setting_current(const std::string &key) {
    if(key == "font") return ui_font_path();
    if(key == "size") return std::to_string(g_settings.ui_font_size());
    if(key == "theme") return g_settings.theme();
    if(key == "hidden") return g_show_hidden ? "1" : "0";
    return std::string();
}

static std::vector<std::pair<std::string, std::string>> setting_options(const std::string &key) {
    std::vector<std::pair<std::string, std::string>> o;
    if(key == "font") {
        for(const auto &f : g_fonts.fonts())
            if(g_fonts.supports_cjk(f.path)) o.push_back({f.path, f.name});
    } else if(key == "size") {
        for(int n = 24; n <= 60; n += 2) o.push_back({std::to_string(n), std::to_string(n)});
    } else if(key == "theme") {
        for(const ThemeDef &t : k_themes) o.push_back({t.id, t.label});
    } else if(key == "hidden") {
        o.push_back({"0", "不显示"});
        o.push_back({"1", "显示"});
    }
    return o;
}

// 主题 / 界面字 / 字号改完之后重来一遍:样式重设、字体重装、整屏重画。
static void reload_ui() {
    apply_theme_values();
    load_fonts();
    apply_style();
    render();
}

static void setting_apply(const std::string &key, const std::string &value) {
    if(key == "theme" || key == "size") {
        // 和 launcher / pjournal 读同一份设置
        g_settings.set(key == "theme" ? "theme" : "ui_font_size", value);
        reload_ui();
        return;
    }
    if(key == "font") {
        g_ui_font_file = value;
        launcher_state_write("ui_font_file", value);
        reload_ui();
        return;
    }
    if(key == "hidden") {
        g_show_hidden = (value == "1");
        g_settings.set("fm_show_hidden", g_show_hidden ? "1" : "0");
        reload_dir();   // 内部会重画
    }
}

static void pick_close_restore() {
    std::string cur = (g_pick_sel >= 0 && g_pick_sel < (int)g_pick_opts.size())
                          ? g_pick_opts[g_pick_sel].first
                          : std::string();
    g_pick_open = false;
    if(g_pick_dlg) {
        lv_obj_delete(g_pick_dlg);
        g_pick_dlg = nullptr;
    }
    if(cur != g_pick_orig) setting_apply(g_pick_key, g_pick_orig);
    else render();
}

static void pick_open(int idx) {
    if(idx < 0 || idx >= k_set_item_count) return;
    const SetItem &it = k_set_items[idx];
    std::vector<std::pair<std::string, std::string>> opts = setting_options(it.key);
    if(opts.empty()) return;
    backlight_osd_hide();
    g_pick_open = true;
    g_pick_key = it.key;
    g_pick_title = it.label;
    g_pick_opts = std::move(opts);
    g_pick_orig = setting_current(it.key);
    g_pick_sel = 0;
    for(size_t i = 0; i < g_pick_opts.size(); ++i)
        if(g_pick_opts[i].first == g_pick_orig) {
            g_pick_sel = (int)i;
            break;
        }
    render();
}

static void pick_close_keep() {
    // 边看边生效已经把值应用过了,这里只要收掉浮层
    std::string v = (g_pick_sel >= 0 && g_pick_sel < (int)g_pick_opts.size())
                        ? g_pick_opts[g_pick_sel].first
                        : std::string();
    g_pick_open = false;
    if(g_pick_dlg) {
        lv_obj_delete(g_pick_dlg);
        g_pick_dlg = nullptr;
    }
    setting_apply(g_pick_key, v);
}

static void pick_move(int delta) {
    int n = (int)g_pick_opts.size();
    if(n <= 0) return;
    int v = g_pick_sel + delta;
    if(v < 0) v = 0;
    if(v >= n) v = n - 1;
    if(v == g_pick_sel) return;
    g_pick_sel = v;
    setting_apply(g_pick_key, g_pick_opts[v].first);   // 边看边生效
}

static void pick_key(int key) {
    if(key == 27) { pick_close_restore(); return; }
    if(key == '\n' || key == '\r' || key == KEY_RIGHT) { pick_close_keep(); return; }
    if(key == KEY_UP || key == 'k') { pick_move(-1); return; }
    if(key == KEY_DOWN || key == 'j') { pick_move(1); return; }
}

static void settings_move(int delta) {
    int v = g_set_sel + delta;
    if(v < 0) v = 0;
    if(v >= k_set_item_count) v = k_set_item_count - 1;
    if(v == g_set_sel) return;
    g_set_sel = v;
    render();
}

static void settings_key(int key) {
    if(key == 27 || key == KEY_BACK_TO_LAUNCHER) {
        g_screen = Screen::Browser;
        render();
        return;
    }
    if(key == KEY_UP || key == 'k') { settings_move(-1); return; }
    if(key == KEY_DOWN || key == 'j') { settings_move(1); return; }
    if(key == '\n' || key == '\r' || key == KEY_RIGHT) pick_open(g_set_sel);
}

// ===========================================================================
// 文件操作
// ===========================================================================

static void clamp_sel();

static void rebuild_rows() {
    g_rows.clear();
    for(size_t i = 0; i < g_all.size(); ++i) {
        if(!g_filter.empty()) {
            // 大小写无关的子串匹配:整体折成小写太费,只折 ASCII 就够用了
            std::string n = g_all[i].name, f = g_filter;
            for(char &c : n) if(c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
            for(char &c : f) if(c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
            if(n.find(f) == std::string::npos) continue;
        }
        g_rows.push_back((int)i);
    }
    clamp_sel();
}

static void load_dir(const std::string &path) {
    std::string err;
    std::vector<FsEntry> out;
    if(!fm_list_dir(path, out, g_show_hidden, err)) {
        toast(err);
        return;
    }
    g_dir = path;
    g_all = std::move(out);
    g_sel = 0;
    g_scroll = 0;
    rebuild_rows();
}

static void reload_dir() {
    std::string dir = g_dir;
    load_dir(dir);
    render();
}

static void browser_up() {
    if(g_dir.empty() || g_dir == "/") {
        toast("已经是根目录");
        return;
    }
    load_dir(fm_parent(g_dir));
    render();
}

static void open_viewer(const std::string &path);
static void close_viewer();

static void browser_activate() {
    if(g_sel < 0 || g_sel >= (int)g_rows.size()) return;
    const FsEntry &e = g_all[g_rows[g_sel]];
    std::string full = fm_join(g_dir, e.name);
    if(e.is_dir) {
        g_filter.clear();
        load_dir(full);
        render();
        return;
    }
    FmKind k = fm_kind_of(full);
    if(k == FmKind::Other) {
        toast("不支持的文件类型:" + e.name);
        return;
    }
    open_viewer(full);
}

static void browser_move(int delta) {
    int n = (int)g_rows.size();
    if(n <= 0) return;
    int v = g_sel + delta;
    if(v < 0) v = 0;
    if(v >= n) v = n - 1;
    if(v == g_sel) return;
    g_sel = v;
    clamp_sel();
    render();
}

static void browser_page(int dir) {
    browser_move(dir * visible_rows());
}

static void clamp_sel() {
    int n = (int)g_rows.size();
    int vis = visible_rows();
    if(n <= 0) {
        g_sel = 0;
        g_scroll = 0;
        return;
    }
    if(g_sel >= n) g_sel = n - 1;
    if(g_sel < 0) g_sel = 0;
    if(g_sel < g_scroll) g_scroll = g_sel;
    if(g_sel >= g_scroll + vis) g_scroll = g_sel - vis + 1;
    if(g_scroll < 0) g_scroll = 0;
}

static void browser_delete() {
    if(g_sel < 0 || g_sel >= (int)g_rows.size()) return;
    const std::string name = g_all[g_rows[g_sel]].name;
    std::string full = fm_join(g_dir, name);
    confirm_begin(name, [full, name] {
        std::string err;
        if(fm_remove(full, err)) toast("已删除 " + name);
        else toast(err);
        reload_dir();
    });
}

static void browser_new(bool dir) {
    prompt_begin(dir ? "新建文件夹" : "新建文件", std::string(),
                 [dir](const std::string &name) {
                     if(name.empty()) { render(); return; }
                     if(!fm_valid_name(name)) { toast("名字里不能有 /"); render(); return; }
                     std::string full = fm_join(g_dir, name);
                     std::string err;
                     bool ok = dir ? fm_create_dir(full, err) : fm_create_file(full, err);
                     if(!ok) toast(err);
                     else toast(std::string(dir ? "已新建文件夹 " : "已新建文件 ") + name);
                     reload_dir();
                 });
}

static void browser_rename() {
    if(g_sel < 0 || g_sel >= (int)g_rows.size()) return;
    const std::string name = g_all[g_rows[g_sel]].name;
    std::string full = fm_join(g_dir, name);
    prompt_begin("重命名", name, [full, name](const std::string &to) {
        if(to.empty() || to == name) { render(); return; }
        if(!fm_valid_name(to)) { toast("名字里不能有 /"); render(); return; }
        std::string err;
        if(fm_rename(full, fm_join(g_dir, to), err)) toast("已改名为 " + to);
        else toast(err);
        reload_dir();
    });
}

static void browser_filter() {
    prompt_begin("过滤(留空显示全部)", g_filter, [](const std::string &f) {
        g_filter = f;
        g_sel = 0;
        g_scroll = 0;
        rebuild_rows();
        render();
    });
}

// ===========================================================================
// 查看器
// ===========================================================================

static void image_release() {
    if(g_img_dsc_valid) {
        lv_image_cache_drop(&g_img_dsc);
        g_img_dsc_valid = false;
    }
}

static void open_text(const std::string &path) {
    std::string err;
    TextDoc doc;
    if(!fm_text_load(path, doc, 8u * 1024 * 1024)) {
        toast(doc.error.empty() ? std::string("读不了这个文件") : doc.error);
        return;
    }
    g_doc = std::move(doc);
    g_text_top = 0;
    g_text_xoff = 0;
    g_screen = Screen::Viewer;
    g_view = ViewKind::Text;
    render();
}

static void open_image(const std::string &path) {
    int cw = screen_w() - ui_px(48);
    int ch = chrome_bottom() - body_top() - ui_px(8);
    if(cw < 64) cw = 64;
    if(ch < 64) ch = 64;

    image_release();
    g_img.reset();
    std::string err;
    if(!fm_image_load(path, g_img, cw, ch, err)) {
        toast(err.empty() ? std::string("解不开这张图") : err);
        return;
    }

    g_img_dsc = lv_image_dsc_t {};
    g_img_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    g_img_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    g_img_dsc.header.w = (uint32_t)g_img.w;
    g_img_dsc.header.h = (uint32_t)g_img.h;
    g_img_dsc.header.stride = (uint32_t)(g_img.w * 2);
    g_img_dsc.data_size = (uint32_t)(g_img.px.size() * 2);
    g_img_dsc.data = (const uint8_t *)g_img.px.data();
    g_img_dsc_valid = true;

    g_img_zoom = 100;
    g_img_ox = 0;
    g_img_oy = 0;
    g_screen = Screen::Viewer;
    g_view = ViewKind::Image;
    render();
}

static void open_video(const std::string &path) {
    g_video.close();
    g_video_buf.clear();
    std::string err;
    if(!g_video.open(path, screen_w(), chrome_bottom() - body_top(), err)) {
        toast(err.empty() ? std::string("放不了这个视频") : err);
        return;
    }
    g_video_buf.assign((size_t)g_video.width() * g_video.height(), 0);
    g_video_ended = false;
    g_screen = Screen::Viewer;
    g_view = ViewKind::Video;
    render();
}

static void open_viewer(const std::string &path) {
    FmKind k = fm_kind_of(path);
    if(k == FmKind::Text) open_text(path);
    else if(k == FmKind::Image) open_image(path);
    else if(k == FmKind::Video) open_video(path);
    else toast("不支持的文件类型");
}

static void close_viewer() {
    if(g_video.is_open()) g_video.close();
    g_screen = Screen::Browser;
    g_view = ViewKind::None;
    render();   // 画布 / lv_image 在这里被销毁
    image_release();
    g_img.reset();
    g_doc = TextDoc();
    g_video_buf.clear();
    g_video_buf.shrink_to_fit();
    g_video_ended = false;
}

static int viewer_visible_lines() {
    int lh = ui_line_h();
    int h = chrome_bottom() - body_top() - ui_px(6);
    int n = lh > 0 ? h / lh : 1;
    return n < 1 ? 1 : n;
}

static void text_move(int delta) {
    int n = (int)g_doc.lines.size();
    int max_top = n - viewer_visible_lines();
    if(max_top < 0) max_top = 0;
    int v = g_text_top + delta;
    if(v < 0) v = 0;
    if(v > max_top) v = max_top;
    if(v == g_text_top) return;
    g_text_top = v;
    render();
}

static void text_scroll_x(int delta) {
    int v = g_text_xoff + delta;
    if(v < 0) v = 0;
    if(v == g_text_xoff) return;
    g_text_xoff = v;
    render();
}

static int image_fit_scale() {
    if(g_img.w <= 0 || g_img.h <= 0) return LV_SCALE_NONE;
    int cw = screen_w() - ui_px(8);
    int ch = chrome_bottom() - body_top() - ui_px(4);
    int sx = cw * 256 / g_img.w;
    int sy = ch * 256 / g_img.h;
    int s = sx < sy ? sx : sy;
    if(s > 256) s = 256;
    if(s < 8) s = 8;
    return s;
}

static int image_scale() {
    int s = image_fit_scale() * g_img_zoom / 100;
    if(s < 8) s = 8;
    if(s > 256 * 8) s = 256 * 8;
    return s;
}

static void image_zoom_step(int dir) {
    int v = g_img_zoom + dir * 25;
    if(v < 25) v = 25;
    if(v > 400) v = 400;
    if(v == g_img_zoom) return;
    g_img_zoom = v;
    render();
}

static void image_pan(int dx, int dy) {
    g_img_ox += dx;
    g_img_oy += dy;
    render();
}

static std::string time_text(double sec) {
    if(sec < 0) sec = 0;
    int s = (int)sec;
    char buf[32];
    snprintf(buf, sizeof(buf), "%d:%02d", s / 60, s % 60);
    return buf;
}

static void video_seek(double delta) {
    if(!g_video.is_open()) return;
    double target = g_video.position() + delta;
    if(target < 0) target = 0;
    if(!g_video.seek(target)) {
        toast("跳转失败");
        return;
    }
    g_video_ended = false;
    render();
}

static void video_toggle_pause() {
    if(!g_video.is_open()) return;
    g_video.set_paused(!g_video.paused());
    render();
}

static void viewer_key(int key) {
    if(key == 27 || key == 'q' || key == 'Q' || key == KEY_BACK_TO_LAUNCHER) {
        close_viewer();
        return;
    }
    if(g_view == ViewKind::Text) {
        if(key == KEY_UP || key == 'k') { text_move(-1); return; }
        if(key == KEY_DOWN || key == 'j') { text_move(1); return; }
        if(key == KEY_LEFT || key == 'h') { text_scroll_x(-4); return; }
        if(key == KEY_RIGHT || key == 'l') { text_scroll_x(4); return; }
        if(key == KEY_PAGE_UP) { text_move(-viewer_visible_lines()); return; }
        if(key == KEY_PAGE_DOWN) { text_move(viewer_visible_lines()); return; }
        if(key == KEY_HOME) { g_text_top = 0; render(); return; }
        if(key == KEY_END) {
            int max_top = (int)g_doc.lines.size() - viewer_visible_lines();
            g_text_top = max_top > 0 ? max_top : 0;
            render();
            return;
        }
        return;
    }
    if(g_view == ViewKind::Image) {
        int step = ui_px(48);
        if(key == KEY_UP || key == 'k') { image_pan(0, step); return; }
        if(key == KEY_DOWN || key == 'j') { image_pan(0, -step); return; }
        if(key == KEY_LEFT || key == 'h') { image_pan(step, 0); return; }
        if(key == KEY_RIGHT || key == 'l') { image_pan(-step, 0); return; }
        if(key == '+' || key == '=') { image_zoom_step(1); return; }
        if(key == '-' || key == '_') { image_zoom_step(-1); return; }
        if(key == 'f' || key == 'F') {
            g_img_zoom = 100;
            g_img_ox = 0;
            g_img_oy = 0;
            render();
            return;
        }
        return;
    }
    if(g_view == ViewKind::Video) {
        if(key == ' ') { video_toggle_pause(); return; }
        if(key == KEY_LEFT || key == 'h') { video_seek(-10.0); return; }
        if(key == KEY_RIGHT || key == 'l') { video_seek(10.0); return; }
        if(key == KEY_UP || key == 'k') { video_seek(-60.0); return; }
        if(key == KEY_DOWN || key == 'j') { video_seek(60.0); return; }
    }
}

// ===========================================================================
// 绘制
// ===========================================================================

static int list_row_h() { return ui_line_h() + ui_px(12); }

static int visible_rows() {
    int h = chrome_bottom() - body_top();
    int rh = list_row_h();
    int n = rh > 0 ? h / rh : 1;
    return n < 1 ? 1 : n;
}

static std::string status_left_text() {
    if(!g_message.empty()) return g_message;
    if(g_prompt_open) return "Enter 确定 · Esc 取消 · Ctrl+Space 切输入法";
    if(g_pick_open) return "↑↓ 选择 · Enter 确定 · Esc 取消";
    if(g_confirm_kind != Confirm::None) return "Enter 确定 · Esc 取消";
    if(g_screen == Screen::Settings) return "↑↓ 选择 · Enter 修改 · Esc 返回";
    if(g_screen == Screen::Viewer) {
        if(g_view == ViewKind::Text) return "↑↓ 滚动 · PgUp/PgDn 翻页 · ←→ 横移 · Esc 返回";
        if(g_view == ViewKind::Image) return "+/- 缩放 · f 适应 · 方向键 平移 · Esc 返回";
        return "空格 暂停 · ←→ 快进退 · ↑↓ 前后 1 分钟 · Esc 返回";
    }
    std::string t = "↑↓ 选择 · Enter 打开 · ← 上级 · a 新建 · r 改名 · d 删除 · / 过滤 · s 设置";
    if(!g_filter.empty()) t = "过滤:" + g_filter + " · " + t;
    if(g_rows.size() > (size_t)visible_rows())
        t += " · " + std::to_string(g_sel + 1) + "/" + std::to_string(g_rows.size());
    return t;
}

static void refresh_status_left() { set_status_left(status_left_text()); }

static void render_browser() {
    std::string title = g_dir.empty() ? std::string("/") : fm_basename(g_dir);
    if(title.empty()) title = "/";
    char datebuf[64];
    time_t now = time(nullptr);
    tm local {};
    localtime_r(&now, &local);
    strftime(datebuf, sizeof(datebuf), "%m月%d日", &local);
    draw_chrome(title + "  " + g_dir, datebuf);

    int rh = list_row_h();
    int vis = visible_rows();
    int x = ui_px(16);
    int w = screen_w() - ui_px(32);
    int inner_h = rh - ui_px(8) - 8;
    int ly = (inner_h - ui_line_h()) / 2;
    if(ly < 0) ly = 0;

    lv_obj_t *empty = nullptr;
    if(g_rows.empty()) {
        int cy = body_top() + ui_px(24);
        empty = label_raw(g_root, g_all.empty() ? "(空目录)" : "(没有匹配的条目)", 0, cy,
                          screen_w(), ui_line_h() + 2);
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(empty, g_theme.muted, 0);
    }

    for(int i = 0; i < vis && g_scroll + i < (int)g_rows.size(); ++i) {
        int idx = g_scroll + i;
        const FsEntry &e = g_all[g_rows[idx]];
        bool sel = idx == g_sel;
        lv_obj_t *row = box_raw(g_root, x, body_top() + i * rh, w, rh - ui_px(8), sel);
        lv_obj_set_user_data(row, (void *)(intptr_t)(idx + 1));

        std::string right;
        if(!e.is_dir) right = fm_human_size(e.size);
        if(e.is_symlink) right = right.empty() ? "→" : right + " →";
        int right_w = right.empty() ? 0 : text_w(right) + ui_px(16);
        int name_w = w - ui_px(20) - right_w;
        if(name_w < ui_px(80)) name_w = ui_px(80);

        std::string label = e.name;
        if(e.is_dir) label += "/";
        lv_obj_t *t = label_raw(row, label, ui_px(8), ly, name_w, ui_line_h() + 2);
        lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
        if(sel) lv_obj_set_style_text_color(t, g_theme.bg, 0);
        else if(e.is_dir) lv_obj_set_style_text_color(t, g_theme.heading, 0);

        if(!right.empty()) {
            lv_obj_t *r = label_raw(row, right, w - ui_px(16) - right_w, ly, right_w,
                                    ui_line_h() + 2);
            lv_obj_set_style_text_align(r, LV_TEXT_ALIGN_RIGHT, 0);
            lv_label_set_long_mode(r, LV_LABEL_LONG_DOT);
            lv_obj_set_style_text_color(r, sel ? g_theme.bg : g_theme.muted, 0);
        }
    }

    draw_status_bar("", main_status_text());
    refresh_status_left();
}

static void render_settings() {
    draw_chrome("设置");

    int row_h = ui_px(64);
    int top = body_top();
    int vis = (chrome_bottom() - top) / row_h;
    if(vis < 1) vis = 1;
    if(vis > k_set_item_count) vis = k_set_item_count;

    int x = ui_px(24);
    int w = screen_w() - ui_px(48);
    int inner_h = row_h - ui_px(8) - 8;
    int ly = (inner_h - ui_line_h()) / 2;
    if(ly < 0) ly = 0;
    for(int i = 0; i < vis; ++i) {
        bool sel = i == g_set_sel;
        lv_obj_t *row = box_raw(g_root, x, top + i * row_h, w, row_h - ui_px(8), sel);
        lv_obj_set_user_data(row, (void *)(intptr_t)(i + 1));
        lv_obj_t *t = label_raw(row,
                                std::string(k_set_items[i].label) + ":  " +
                                    setting_display(k_set_items[i].key),
                                ui_px(10), ly, w - ui_px(32), ui_line_h() + 2);
        lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_color(t, sel ? g_theme.bg : g_theme.fg, 0);
    }

    draw_status_bar("", main_status_text());
    refresh_status_left();
}

static void render_picker() {
    int total = (int)g_pick_opts.size();
    if(total == 0) return;

    int row_h = ui_px(44);
    if(row_h < ui_line_h() + ui_px(16)) row_h = ui_line_h() + ui_px(16);
    int pad = ui_px(10);
    int head = ui_line_h() + ui_px(12);
    int avail = chrome_bottom() - ui_px(16);
    int vis = total > 8 ? 8 : total;
    while(vis > 1 && head + vis * row_h + pad > avail) vis--;
    int box_w = ui_px(640);
    if(box_w > screen_w() - ui_px(40)) box_w = screen_w() - ui_px(40);
    int box_h = head + vis * row_h + pad;

    lv_obj_t *p = box_raw(g_root, (screen_w() - box_w) / 2, (chrome_bottom() - box_h) / 2,
                          box_w, box_h, false);
    lv_obj_set_style_bg_color(p, g_theme.bg, 0);
    lv_obj_set_style_border_width(p, 2, 0);
    lv_obj_t *t = label_raw(p, g_pick_title, ui_px(6), ui_px(2), box_w - ui_px(24),
                            ui_line_h() + 2);
    lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);

    int scroll = 0;
    if(total > vis) {
        scroll = g_pick_sel - vis / 2;
        if(scroll < 0) scroll = 0;
        if(scroll + vis > total) scroll = total - vis;
    }
    int row_w = box_w - pad * 2 - 8;
    int lh = ui_line_h();
    for(int i = 0; i < vis; ++i) {
        int oi = scroll + i;
        bool sel = oi == g_pick_sel;
        lv_obj_t *r = box_raw(p, pad, head + i * row_h, row_w, row_h - ui_px(6), sel);
        lv_obj_set_user_data(r, (void *)(intptr_t)(oi + 1));
        int ry = (row_h - ui_px(6) - 8 - lh) / 2;
        if(ry < 0) ry = 0;
        lv_obj_t *l = label_raw(r, g_pick_opts[oi].second, ui_px(8), ry, row_w - ui_px(16), lh + 2);
        lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
        if(sel) lv_obj_set_style_text_color(l, g_theme.bg, 0);
    }
    lv_obj_move_foreground(p);
    g_pick_dlg = p;
}

static void render_text_viewer() {
    std::string right = g_doc.encoding;
    if(g_doc.truncated) right += " · 已截断";
    right += " · " + std::to_string(g_doc.lines.size()) + " 行";
    draw_chrome("文本", right);

    int lh = ui_line_h();
    int vis = viewer_visible_lines();
    int x = ui_px(16);
    int w = screen_w() - ui_px(32);
    int n = (int)g_doc.lines.size();
    if(g_text_top > n) g_text_top = n > 0 ? n - 1 : 0;

    for(int i = 0; i < vis && g_text_top + i < n; ++i) {
        const std::string &line = g_doc.lines[g_text_top + i];
        std::string shown = g_text_xoff ? utf8_skip(line, g_text_xoff) : line;
        lv_obj_t *l = label_raw(g_root, shown, x, body_top() + i * lh, w, lh + 2);
        lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
    }

    draw_status_bar("", main_status_text());
    refresh_status_left();
}

static void render_image_viewer() {
    // 显示的是相对原图的真实比例,不是相对「适应窗口」的倍数 —— 一张 4000px 的图
    // 刚打开时是缩到 39% 显示,报「100%」会让人以为在看原尺寸。
    std::string right = std::to_string(g_img.w) + "×" + std::to_string(g_img.h);
    right += " · " + std::to_string((image_scale() * 100 + 128) / 256) + "%";
    draw_chrome("图片", right);

    if(!g_img_dsc_valid || g_img.w <= 0) {
        draw_status_bar("", main_status_text());
        refresh_status_left();
        return;
    }

    lv_obj_t *img = lv_image_create(g_root);
    lv_image_set_src(img, &g_img_dsc);
    lv_obj_set_size(img, screen_w(), chrome_bottom() - body_top());
    lv_obj_set_pos(img, 0, body_top());
    lv_image_set_scale(img, (uint32_t)image_scale());
    lv_image_set_offset_x(img, g_img_ox);
    lv_image_set_offset_y(img, g_img_oy);
    lv_obj_remove_flag(img, LV_OBJ_FLAG_CLICKABLE);

    draw_status_bar("", main_status_text());
    refresh_status_left();
}

static void render_video_viewer() {
    std::string right;
    if(g_video.is_open()) {
        right = time_text(g_video.position());
        if(g_video.duration() > 0) right += " / " + time_text(g_video.duration());
        if(g_video.paused()) right = "暂停 · " + right;
    }
    draw_chrome("视频", right);

    g_canvas = nullptr;
    if(g_video.is_open() && g_video.width() > 0 && !g_video_buf.empty()) {
        int vw = g_video.width(), vh = g_video.height();
        int cw = screen_w(), ch = chrome_bottom() - body_top();
        lv_obj_t *cv = lv_canvas_create(g_root);
        lv_obj_set_size(cv, vw, vh);
        lv_canvas_set_buffer(cv, g_video_buf.data(), vw, vh, LV_COLOR_FORMAT_RGB565);
        lv_obj_set_pos(cv, (cw - vw) / 2, body_top() + (ch - vh) / 2);
        lv_obj_remove_flag(cv, LV_OBJ_FLAG_CLICKABLE);
        g_canvas = cv;
    }

    draw_status_bar("", main_status_text());
    refresh_status_left();
}

static void render_viewer() {
    if(g_view == ViewKind::Text) render_text_viewer();
    else if(g_view == ViewKind::Image) render_image_viewer();
    else if(g_view == ViewKind::Video) render_video_viewer();
    else {
        draw_chrome("?");
        draw_status_bar("", main_status_text());
        refresh_status_left();
    }
}

static void render() {
    // 整屏重画:控件数就这些,重画比跟踪一堆指针的失效情况省心。浮层挂在同一个层上,
    // 一并作废(进到这儿时它们本来就是关着的,输入浮层除外 —— 那个不重画)。
    lv_obj_clean(g_root);
    g_status = nullptr;
    g_status_right = nullptr;
    g_chrome_right = nullptr;
    g_power_dlg = nullptr;
    g_bl_osd = nullptr;
    g_bl_osd_fill = nullptr;
    g_bl_osd_pct = nullptr;
    g_confirm_dlg = nullptr;
    g_pick_dlg = nullptr;
    g_canvas = nullptr;

    if(g_screen == Screen::Settings) render_settings();
    else if(g_screen == Screen::Viewer) render_viewer();
    else render_browser();

    // 浮层最后画,保证在最上层
    if(g_pick_open) render_picker();
    if(g_power_stage) draw_power_menu();
}

// ===========================================================================
// 对外接口
// ===========================================================================

void fm_ui_create() {
    g_ui_font_file = launcher_state_read("ui_font_file");
    g_show_hidden = g_settings.get("fm_show_hidden", "0") == "1";

    apply_theme_values();
    g_root = lv_screen_active();
    lv_obj_remove_style_all(g_root);
    lv_obj_remove_flag(g_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_style_init(&g_style);
    load_fonts();
    apply_style();

    typix_ime().begin();
    typix_ime().set_width_fn(ime_measure_width);

    g_screen = Screen::Browser;
    g_view = ViewKind::None;
    g_filter.clear();
    g_message.clear();
    g_prompt_open = false;
    g_pick_open = false;

    const char *home = getenv("HOME");
    load_dir(home && *home ? std::string(home) : std::string("/"));
    render();
}

// 小智浮层的过桥:把本文件的 static(root/字体/配色/尺寸)交给共用的 voice_overlay
// (pjournal 树 src/voice_overlay.cpp,13 个 app 一份)。
static voice_overlay::Style fm_voice_style() {
    voice_overlay::Style st;
    st.root = g_root;
    st.font = g_ui_font;
    st.bg = g_theme.bg;
    st.fg = g_theme.fg;
    st.muted = g_theme.muted;
    st.screen_w = screen_w();
    st.screen_h = screen_h();
    st.bottom = chrome_bottom();
    st.px = ui_px;
    // 电源菜单 / 确认框 / 输入浮层 / 选项浮层都是全屏模态的,盖上去只会显得乱。
    st.blocked = [] {
        return g_power_stage != 0 || g_confirm_kind != Confirm::None ||
               g_prompt_open || g_pick_open;
    };
    return st;
}

void fm_ui_tick() {
    // 小智浮层(长按空格 / 顶排 △ 叫起来的那个):照 daemon 写在 state/phase 里的短词画。
    voice_overlay::tick(fm_voice_style());

    if(g_bl_osd_until && (int32_t)(lv_tick_get() - g_bl_osd_until) >= 0) backlight_osd_hide();
    if(!g_message.empty() && (int32_t)(lv_tick_get() - g_message_until) >= 0) {
        g_message.clear();
        refresh_status_left();
    }

    // 视频:把后台线程刚读到的整帧拷进画布缓冲,再让 LVGL 重画那一块。
    if(g_screen == Screen::Viewer && g_view == ViewKind::Video && g_canvas && g_video.is_open() &&
       !g_video_buf.empty()) {
        if(g_video.take_frame(g_video_buf.data())) {
            lv_obj_invalidate(g_canvas);
            if(g_video.duration() > 0 && g_chrome_right) {
                std::string r = time_text(g_video.position()) + " / " + time_text(g_video.duration());
                if(g_video.paused()) r = "暂停 · " + r;
                lv_label_set_text(g_chrome_right, r.c_str());
            }
        }
        if(!g_video_ended && g_video.at_end()) {
            g_video_ended = true;
            toast("播放结束");
        }
    }

    // 语音听写:识别结果落到改名/新建那个输入框。状态栏借来显示录音/识别,出错留 3 秒
    // —— 借的就是 g_message 这块牌子,所以每 tick 给它续期,不然 1845 那行会中途清掉。
    static int voice_bar = 0;  // 0=没占用 1=录音/识别中 2=错误留字
    static uint32_t voice_bar_until = 0;
    static bool voice_bar_shown = false;
    static std::string voice_text;
    std::string verr;
    voice_hold_poll(g_prompt_ta, verr);
    if(!verr.empty()) {
        voice_bar = 2;
        voice_bar_until = lv_tick_get() + 3000;
        voice_text = verr;
    } else if(voice_active()) {
        voice_bar = 1;
        voice_text = voice_status_text();
    } else if(voice_bar == 1) {
        voice_bar = 0;
        voice_text.clear();
    } else if(voice_bar == 2 && (int32_t)(lv_tick_get() - voice_bar_until) >= 0) {
        voice_bar = 0;
        voice_text.clear();
    }
    if(voice_bar != 0) {
        voice_bar_shown = true;
        if(g_message != voice_text) {
            g_message = voice_text;
            refresh_status_left();
        }
        g_message_until = lv_tick_get() + 3000;
    } else if(voice_bar_shown) {
        voice_bar_shown = false;
        g_message.clear();
        g_message_until = 0;
        refresh_status_left();
    }

    // 状态栏右侧:时间 / WiFi / 电池
    static std::string last_right;
    static uint32_t next_right_ms = 0;
    uint32_t now = lv_tick_get();
    if(next_right_ms == 0 || (int32_t)(now - next_right_ms) >= 0) {
        next_right_ms = now + 5000;
        std::string right = main_status_text();
        if(right != last_right && g_status_right) lv_label_set_text(g_status_right, right.c_str());
        last_right = right;
    }
}

bool fm_ui_should_quit() { return g_quit_requested; }

void fm_ui_tap(int x, int y, void *obj) {
    if(g_power_stage) return;

    if(g_bl_osd_until) backlight_osd_hide();

    if(g_confirm_kind != Confirm::None) {
        if(g_confirm_dlg) {
            lv_area_t a {};
            lv_obj_get_coords(g_confirm_dlg, &a);
            if(x < a.x1 || x > a.x2 || y < a.y1 || y > a.y2) confirm_close();
        }
        return;
    }
    if(g_prompt_open) {
        if(g_prompt_dlg) {
            lv_area_t a {};
            lv_obj_get_coords(g_prompt_dlg, &a);
            if(x < a.x1 || x > a.x2 || y < a.y1 || y > a.y2) prompt_finish(false);
        }
        return;
    }
    if(g_pick_open) {
        lv_obj_t *o = (lv_obj_t *)obj;
        for(; o; o = lv_obj_get_parent(o)) {
            void *ud = lv_obj_get_user_data(o);
            if(ud) {
                int idx = (int)(intptr_t)ud - 1;
                if(idx >= 0 && idx < (int)g_pick_opts.size()) {
                    g_pick_sel = idx;
                    pick_close_keep();
                }
                return;
            }
        }
        // 点在浮层里但没落在任何一行上(边框、标题、行间空隙):什么也别做。这里
        // 不当作「点框外」——底下压着的可能正是用户正在挑的那个值。
        if(g_pick_dlg) {
            lv_area_t a {};
            lv_obj_get_coords(g_pick_dlg, &a);
            if(x >= a.x1 && x <= a.x2 && y >= a.y1 && y <= a.y2) return;
        }
        pick_close_restore();   // 点框外 = Esc:把预览过的值还回去
        return;
    }

    if(g_screen == Screen::Viewer) {
        close_viewer();
        return;
    }

    if(g_screen == Screen::Settings) {
        lv_obj_t *o = (lv_obj_t *)obj;
        for(; o; o = lv_obj_get_parent(o)) {
            void *ud = lv_obj_get_user_data(o);
            if(ud) {
                int idx = (int)(intptr_t)ud - 1;
                if(idx >= 0 && idx < k_set_item_count) {
                    g_set_sel = idx;
                    pick_open(idx);
                }
                return;
            }
        }
        return;
    }

    // 浏览页:点上标题带 = 回上级,点条目 = 打开
    lv_obj_t *o = (lv_obj_t *)obj;
    for(; o; o = lv_obj_get_parent(o)) {
        void *ud = lv_obj_get_user_data(o);
        if(ud) {
            int idx = (int)(intptr_t)ud - 1;
            if(idx >= 0 && idx < (int)g_rows.size()) {
                g_sel = idx;
                clamp_sel();
                browser_activate();
            }
            return;
        }
    }
    if(y < body_top()) browser_up();
}

// ===========================================================================
// linux_input.cpp 要的那几个符号
// ===========================================================================

extern "C" void app_ui_handle_key(int key) {
    // 电源菜单是模态的,吃掉所有按键(第二级确认里 Esc 是返回菜单,不是关掉)
    if(g_power_stage) { power_menu_key(key); return; }
    if(key == KEY_POWER) { power_menu_begin(); return; }
    if(key == KEY_BACKLIGHT_UP || key == KEY_BACKLIGHT_DOWN) {
        backlight_osd_step(key == KEY_BACKLIGHT_UP ? 1 : -1);
        return;
    }
    // 背光浮层是非模态的:Esc 只收浮层,其余按键先收掉再照常下发。
    if(g_bl_osd_until) {
        if(key == 27) { backlight_osd_hide(); return; }
        backlight_osd_hide();
    }

    // ✕:回启动器。这是唯一的退出路径。
    if(key == KEY_BACK_TO_LAUNCHER) {
        g_quit_requested = true;
        return;
    }

    // 确认框 / 输入浮层 / 选项浮层都是模态的,吃掉所有按键
    if(g_confirm_kind != Confirm::None) { confirm_key(key); return; }
    if(g_prompt_open) { prompt_key(key); return; }
    if(g_pick_open) { pick_key(key); return; }

    // 小智浮层贴在屏幕最上面,返回键先收它(会话在 daemon 那边照跑)。放在模态之后 ——
    // 模态开着时浮层本来就收着,轮不到它抢 Esc。
    if(voice_overlay::handle_key(key)) return;

    if(g_screen == Screen::Settings) { settings_key(key); return; }
    if(g_screen == Screen::Viewer) { viewer_key(key); return; }

    if(key == KEY_UP || key == 'k') { browser_move(-1); return; }
    if(key == KEY_DOWN || key == 'j') { browser_move(1); return; }
    if(key == KEY_PAGE_UP) { browser_page(-1); return; }
    if(key == KEY_PAGE_DOWN) { browser_page(1); return; }
    if(key == KEY_HOME) { browser_move(-(int)g_rows.size()); return; }
    if(key == KEY_END) { browser_move((int)g_rows.size()); return; }
    if(key == '\n' || key == '\r' || key == KEY_RIGHT) { browser_activate(); return; }
    if(key == KEY_LEFT || key == 'h' || key == 27) { browser_up(); return; }
    if(key == 'a') { browser_new(false); return; }
    if(key == 'A') { browser_new(true); return; }
    if(key == 'r' || key == 'R') { browser_rename(); return; }
    if(key == 'd' || key == 'D') { browser_delete(); return; }
    if(key == '/') { browser_filter(); return; }
    if(key == '.') {
        g_show_hidden = !g_show_hidden;
        g_settings.set("fm_show_hidden", g_show_hidden ? "1" : "0");
        toast(g_show_hidden ? "显示隐藏文件" : "不显示隐藏文件");
        reload_dir();
        return;
    }
    if(key == 's' || key == 'S') {
        backlight_osd_hide();
        g_screen = Screen::Settings;
        g_set_sel = 0;
        g_pick_open = false;
        render();
        return;
    }
}

extern "C" void app_ui_request_quit() {
    // Ctrl+Q:和顶部 ✕ 同一条路,退出本程序回启动器
    g_quit_requested = true;
}

extern "C" bool app_ui_is_main_screen() {
    // 浏览页算「主屏」——linux_input.cpp 里 Ctrl+Q 的退出分支只在这里成立。设置页和
    // 查看器里 Ctrl+Q 不该把整个程序带走(用户还在看东西),那里用 ✕。
    return g_screen == Screen::Browser && !g_prompt_open && !g_pick_open &&
           g_confirm_kind == Confirm::None && !g_power_stage;
}

// 按住空格说话。只有弹出的那个输入框(改名/新建/过滤都是同一块 ta)开着时才接管,
// 浏览页里长按空格什么都不做。退格抹掉 tty 已经打进输入框的那个空格、开录、松手收尾
// 都在 voice_hold 里(和日记那几家共用一份)。
extern "C" bool app_ui_voice_hold_begin() {
    if(!g_prompt_ta) return false;
    return voice_hold_begin();
}

extern "C" void app_ui_voice_hold_end() { voice_hold_end(); }
