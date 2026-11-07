#include "launcher_ui.h"

#include "apps.h"
#include "backlight.h"
#include "font_manager.h"
#include "key_codes.h"
#include "linux_volume.h"
#include "process_utils.h"
#include "safe_file.h"
#include "settings.h"
#include "voice_overlay.h"
#include "wifi_manager.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <lvgl.h>
#include <net/if.h>
#include <src/misc/lv_text_private.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

// ===========================================================================
// 主题:和 pjournal 的 app_ui.cpp 是同一张表
// ===========================================================================
// 两边读的是同一份设置(~/.pjournal-lvgl/settings/theme),主题一改要一起变,所以
// 这张表只能抄一份过来。这是本工程唯一刻意重复的东西;pjournal 以后加主题,这里
// 也要跟着加一条。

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
static lv_font_t *g_ui_font = nullptr;
static lv_font_t *g_icon_font = nullptr;

// 启动器独有的两个设置,存 ~/.typix-launcher/(和 app 的设置分开放)。主题和界面字号不在这里
// —— 那两个跟 pjournal 共用 ~/.pjournal-lvgl/settings/,见 APPS.md 第 6 节。
static std::string g_ui_font_file;   // 界面字体路径,空 = 内置默认那支
static std::string g_icon_style;     // "grid" | "compact"

static void apply_theme_values() {
    const ThemeDef &t = *theme_def(g_settings.theme());
    g_theme = {lv_color_hex(t.bg), lv_color_hex(t.fg), lv_color_hex(t.muted),
               lv_color_hex(t.accent), lv_color_hex(t.heading)};
}

// 浮层(电源菜单 / 背光·音量提示)的句柄和截止时刻。render() 一刀清空 g_root,
// 所以那里会把它们一并置空;实现见下面各自的章节,这里先立出来给 render 用。
// (小智那块浮层不在这儿 —— 句柄在共用的 voice_overlay 里,自己盯着失效。)
static lv_obj_t *g_power_dlg = nullptr;
static lv_obj_t *g_osd = nullptr;
static lv_obj_t *g_osd_fill = nullptr;
static lv_obj_t *g_osd_pct = nullptr;
static uint32_t g_osd_until = 0;
static void osd_hide();

// ===========================================================================
// 界面尺寸 / 控件原语
// ===========================================================================
// 与 pjournal 的 app_ui.cpp 同一套规矩:界面里写死的像素值是照 27 号界面字量出来的
// (那个字号下 Go-LavaPropo 的行高正好等于字号),字号一改,纵向尺寸一律过 ui_px()
// 按同比例换算,控件跟着字号长,框里不会装不下文字。横向不缩放 —— 屏宽是定死的,
// 宽度跟着字号变只会把排版拉乱。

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

// 纵坐标已经是实际像素(从 chrome_bottom()/screen_h() 算出来的)时用 label_raw,
// 它不再缩放,否则会和调用方的计算叠一层。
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

static int screen_w() {
    lv_display_t *disp = lv_display_get_default();
    return disp ? lv_display_get_horizontal_resolution(disp) : 1024;
}

static int screen_h() {
    lv_display_t *disp = lv_display_get_default();
    return disp ? lv_display_get_vertical_resolution(disp) : 768;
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

// 图标字体(Nerd Font)的 PUA 字形在字宽里基本靠左,照字宽居中会让墨迹整体偏右;
// 而且它们的墨迹普遍比字宽宽得多(fa-tv 墨迹 0.96 em,字宽只有 0.5 em)。LVGL 把
// 文字裁在标签自己的坐标上(lv_label.c 里 txt_clip = txt_coords ∩ clip_area),
// 标签按内容自适应就只有半个字形宽,宽字形右半边会被切掉 —— 所以标签必须铺满整个
// 图标框(宽度给满、文字居中),再按字形墨迹盒(ofs_x/box_w)补一次偏移。
static void center_ink(lv_obj_t *lbl, int box_w, const char *txt) {
    lv_obj_set_size(lbl, box_w, LV_SIZE_CONTENT);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    int dx = 0;
    const lv_font_t *f = lv_obj_get_style_text_font(lbl, LV_PART_MAIN);
    if(f && txt && *txt) {
        uint32_t idx = 0;
        uint32_t cp = lv_text_encoded_next(txt, &idx);
        lv_font_glyph_dsc_t dsc {};
        if(lv_font_get_glyph_dsc(f, &dsc, cp, 0) && dsc.box_w)
            dx = (int)dsc.adv_w / 2 - dsc.ofs_x - dsc.box_w / 2;
    }
    lv_obj_align(lbl, LV_ALIGN_CENTER, dx, 0);
}

static void set_status_left(const std::string &left) {
    if(g_status) lv_label_set_text(g_status, left.c_str());
}

// 状态栏左右两块是共用那 1000px 的:右边「时间 + WiFi + 电池」会变宽(小时/分钟位数、
// 电量从 100% 掉到 9%),界面字号一拉大(≥54)两边各自铺满整行就直接叠字 —— 网格那行
// 「←→↑↓ 选择 · Enter 启动」在字号 60 时就是这么叠的。所以右边那格改成按内容自适应、
// 贴右缘,左边这格按右边实测宽度收窄,放不下给省略号(LV_LABEL_LONG_DOT)。
static void fit_status_left() {
    if(!g_status) return;
    int right_w = 0;
    if(g_status_right) {
        lv_obj_update_layout(g_status_right);  // 刚 set_text 完,不先排版量到的是旧宽度
        right_w = (int)lv_obj_get_width(g_status_right) + 16;  // 中间留一口气
    }
    int w = screen_w() - 16 - right_w;
    if(w < 80) w = 80;  // 右边长到离谱时,别把左边挤没
    lv_obj_set_width(g_status, w);
}

static int status_bar_h() {
    int lh = lv_font_get_line_height(g_ui_font ? g_ui_font : LV_FONT_DEFAULT);
    if(lh < 16) lh = 16;
    return lh + 8;
}
static int status_bar_y() { return screen_h() - 4 - status_bar_h(); }
static int chrome_bottom() { return status_bar_y() - 4; }

// right 非空时在状态栏右侧另起一个靠右对齐的标签(时间 + WiFi + 电池)
static void draw_status_bar(const std::string &left = "", bool align_right = false,
                            const std::string &right = "") {
    int y = status_bar_y();
    int h = status_bar_h();
    g_status = label_raw(g_root, left, 8, y, 1000, h);
    lv_obj_set_style_text_align(g_status, align_right ? LV_TEXT_ALIGN_RIGHT : LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_border_width(g_status, 1, LV_PART_MAIN);
    lv_obj_set_style_border_side(g_status, LV_BORDER_SIDE_TOP, LV_PART_MAIN);
    lv_obj_set_style_pad_top(g_status, 4, 0);
    // 宽度是 fit_status_left() 现算的,超长就省略 —— 默认的 WRAP 会在状态栏这一行高的
    // 框里折出第二行,再被裁掉半截。
    lv_label_set_long_mode(g_status, LV_LABEL_LONG_DOT);
    g_status_right = nullptr;
    if(!right.empty()) {
        // 右边这格按内容自适应、贴屏幕右缘:左边那格的宽度要靠它的实测宽度收,所以
        // 不能再像以前那样也铺满 1000px(见 fit_status_left)。
        g_status_right = label_raw(g_root, right, 8, y, LV_SIZE_CONTENT, h);
        lv_obj_align(g_status_right, LV_ALIGN_TOP_RIGHT, -8, y);
        lv_obj_set_style_text_align(g_status_right, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_style_pad_top(g_status_right, 4, 0);
    }
    fit_status_left();
}

// ===========================================================================
// 状态栏右侧:时间 / WiFi / 电池(和 pjournal 主页右边完全一致)
// ===========================================================================

static std::string trim_copy(std::string s) {
    while(!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t'))
        s.pop_back();
    size_t start = 0;
    while(start < s.size() && (s[start] == ' ' || s[start] == '\t' || s[start] == '\n' || s[start] == '\r'))
        ++start;
    return start ? s.substr(start) : s;
}

// 沿用 tmux 状态栏的 Nerd Font 电池图标:F702(满)…F70B(空)是电量格,
// F701 闪电表示充电、F700 表示放电。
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

// U+3237 满格 = 已连接,U+F1EB 线框 = 接口在但没连上,U+3239 斜杠 = WiFi 关闭。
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

// g_wifi.status() 每次都 fork 一个 wpa_cli。状态栏那份自己缓存 5s,这里另给 WiFi 管理页
// 一份 3s 的:设置页每按一次键就整屏重画,不缓存的话一次会话能 fork 出几百个 wpa_cli。
// 连接/断开这类会改变状态的动作完成后主动作废(wifi_status_invalidate)。
static WifiStatus g_wifi_st_cache;
static uint32_t g_wifi_st_next_ms = 0;

static const WifiStatus &wifi_status_cached() {
    uint32_t now = lv_tick_get();
    if(g_wifi_st_next_ms && (int32_t)(now - g_wifi_st_next_ms) < 0) return g_wifi_st_cache;
    g_wifi_st_cache = g_wifi.status();
    g_wifi_st_next_ms = now + 3000;
    return g_wifi_st_cache;
}

static void wifi_status_invalidate() { g_wifi_st_next_ms = 0; }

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

// 界面正文字体固定用这一支,和 pjournal 一样:装在谁家的 .fonts 下、甚至
// /usr/share/fonts 下都认,不写死路径。
static const char *k_ui_font_name = "Go-LavaPropo-NF-R.ttf";

static std::string ui_font_path() {
    // 设置里挑的那支优先。不支持中文的一律不接受 —— 整个界面都是中文,装上去就是满屏
    // 豆腐,不如退回默认(和 pjournal 的 ui_font_path 同一条守则)。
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

// 图标字体单独钉一支,不跟着「界面字体」那个设置走:设置里换成正文字体(宋体/明朝那些),
// 图标码位在新字体上基本都没有,整格就变成豆腐。NF-Propo.ttf 是一支**只有图标、没有汉字**
// 的 nerd font(用户 2026-09-29 用 FontCreator 收的 NF-Mono 比例版,含自绘的 flomo U+F1AF1
// 和 B站 U+F1AF2),给图标专用正合适。和界面字体同一条守则:文件名就是约定,装到谁家的
// .fonts 下都认,不写死路径。
//
// 这里**不能**拿 supports_cjk 去验它 —— 它本来就没有汉字,验了必然被否掉。
static const char *k_icon_font_name = "NF-Propo.ttf";

static std::string icon_font_path() {
    const char *home = getenv("HOME");
    if(home && *home) {
        std::string p = std::string(home) + "/.fonts/" + k_icon_font_name;
        if(g_fonts.supports_symbols(p)) return p;
    }
    for(const auto &f : g_fonts.fonts())
        if(f.name == k_icon_font_name) return f.path;
    return std::string();
}

// 主题和界面字落到 g_root 的样式上。设置里改完要能重来一遍,所以先 reset 再设
// (lv_obj_add_style 自己会先把同一个 style 摘掉,重复加不会堆叠)。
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
// 布局:一排装得下就是一排,装不下才往下排
// ===========================================================================
// 「图标排列风格」就是下面这张表里的一行。两种风格共用同一套瓷砖渲染,只有列数、行数和
// 留白不同 —— 格子尺寸和图标字号本来就是按剩下的空间反推的,换个风格整页自然重排。

struct IconStyleDef {
    const char *id;
    const char *label;
    int cols;
    int max_rows;
    int margin_ref;   // 左右留白(照 27 号界面字量的,过 ui_px 换算)
    int gap_ref;      // 格子间距
};

static const IconStyleDef k_icon_styles[] = {
    {"grid", "网格", 4, 2, 40, 16},
    {"compact", "紧凑", 6, 3, 24, 10},
};

static const IconStyleDef *icon_style_def() {
    for(const IconStyleDef &s : k_icon_styles)
        if(g_icon_style == s.id) return &s;
    return &k_icon_styles[0];
}

static int grid_cols() { return icon_style_def()->cols; }

struct Layout {
    int cols = 4;
    int rows = 1;
    int per_page = 8;
    int cell_w = 0;
    int cell_h = 0;
    int gap = 0;
    int grid_x = 0;
    int grid_y = 0;
    int page_count = 1;
    int page = 0;
    int on_page = 0;
};

static Layout g_layout;

static int title_h() { return ui_px(34); }
static int title_y() { return ui_px(12); }
static int title_line_y() { return title_y() + title_h() + ui_px(8); }
static int grid_band_top() { return title_line_y() + ui_px(18); }

static Layout layout_for(int count, int sel) {
    const IconStyleDef &st = *icon_style_def();
    Layout L;
    L.cols = st.cols;
    L.gap = ui_px(st.gap_ref);
    if(L.gap < 6) L.gap = 6;
    int margin = ui_px(st.margin_ref);
    if(margin < 16) margin = 16;
    L.cell_w = (screen_w() - margin * 2 - (st.cols - 1) * L.gap) / st.cols;

    const int per_page = st.cols * st.max_rows;
    L.per_page = per_page;
    L.page_count = count <= 0 ? 1 : (count + per_page - 1) / per_page;
    L.page = count <= 0 ? 0 : (sel / per_page);
    if(L.page >= L.page_count) L.page = L.page_count - 1;
    if(L.page < 0) L.page = 0;
    L.on_page = count - L.page * per_page;
    if(L.on_page > per_page) L.on_page = per_page;
    if(L.on_page < 0) L.on_page = 0;

    // 一行都排不满时一排大图标比多行小图标好看;一行放不下才往下排。
    L.rows = L.on_page > st.cols ? st.max_rows : 1;

    int band = chrome_bottom() - grid_band_top();
    if(band < ui_px(80)) band = ui_px(80);
    int row_space = (band - (L.rows - 1) * L.gap) / L.rows;
    int h = row_space;
    // 一排时 h 等于整个 band(字号一大能到 500+px),单个 app 就被拉成一根细长条。
    // 按宽高比封顶,让格子始终是竖着的方块,不随 app 数量变形。
    int cap = L.cell_w * 3 / 2;
    if(h > cap) h = cap;
    // 太小的格子不好按,但「最小高度」绝不能顶破 band —— 紧凑风格排三行时行高本来就
    // 可能比这个下限还小,硬撑上去整排会压到状态栏。
    int min_h = ui_px(80);
    if(min_h > row_space) min_h = row_space;
    if(h < min_h) h = min_h;
    if(h < 1) h = 1;
    L.cell_h = h;

    int total_w = st.cols * L.cell_w + (st.cols - 1) * L.gap;
    L.grid_x = (screen_w() - total_w) / 2;
    int total_h = L.rows * L.cell_h + (L.rows - 1) * L.gap;
    L.grid_y = grid_band_top() + (band - total_h) / 2;
    return L;
}

// 图标框的高度:格高的 58%,但格子被压得很扁时(紧凑风格 + 大字号,一排三行)得把名字
// 那一行让出来,否则名字会被顶出格子。load_icon_font 和 draw_tile 必须用同一个值,不然
// 图标字号和框对不上。
static int tile_icon_h() {
    int inner_h = g_layout.cell_h - 8;
    int gap = ui_px(8);
    int name_h = ui_line_h() + 2;
    int h = inner_h * 58 / 100;
    if(h + gap + name_h > inner_h) {
        h = inner_h - gap - name_h;
        if(h < ui_line_h()) h = ui_line_h();
    }
    return h;
}

// 图标字号按格子反推,并且封顶在格宽的 7/8 —— 不让一个大字形捅出格子。上限比"看着够"
// 稍松一点是有意的:字号调大后格子会跟着变高(一排时尤其高),这时图标受格高支配,
// 卡太死就会在格子里留一大片空白。
static void load_icon_font() {
    // 没装那支图标字体才退回界面字体 —— 也就是旧行为(图标跟着界面字体走,换了字体可能缺)。
    // 退回那条路要继续守着 supports_cjk;直接命中图标字体时不能守,理由见 icon_font_path()。
    std::string path = icon_font_path();
    if(path.empty()) {
        path = ui_font_path();
        if(!g_fonts.supports_cjk(path)) path = g_fonts.default_font_path();
    }
    int inner_w = g_layout.cell_w - 8;
    int px = tile_icon_h() - ui_px(12);
    int cap = inner_w * 7 / 8;
    if(px > cap) px = cap;
    if(px < 24) px = 24;
    g_icon_font = g_fonts.load(path, px);
}

// ===========================================================================
// 状态与自动启动
// ===========================================================================

static std::vector<AppEntry> g_apps;
static int g_sel = 0;
static std::string g_launch_request;
static std::string g_error;

// 「调整顺序」模式:长按一格把它拿起来,方向键/滑动挪位置,回车落盘,Esc 放回原处。
static bool g_move_mode = false;
static int g_move_from = 0;   // 拿起来时它在 g_apps 里的下标
// 刚滑完这一下。LVGL 抬手时照样会给一格发 CLICKED(indev_proc_release 只看 scroll_obj,
// 不看这一按有没有被认成手势),不在点击回调里压一下,滑一页就会顺手把 app 启动了。
static uint32_t g_swipe_at = 0;
static constexpr uint32_t kSwipeClickGuardMs = 300;

// 界面自己有几页:网格、设置、WiFi 管理、小智。后三个都是设置页里的行进去的,不是
// 另一个进程 —— 启动器 exec 出去就没命了,开不了子进程。
enum class Screen { Grid, Settings, Wifi, Xiaozhi };
static Screen g_screen = Screen::Grid;

static void render();
static void reload_ui();
static void settings_begin();

// 选项选择浮层(设置页里 Enter 弹出来的那一列)。浮层开着的时候 ↑↓ 是「边看边生效」,
// 所以在任何地方重画都得能补一层上去。
static bool g_pick_open = false;
static int g_pick_sel = 0;
static std::string g_pick_key, g_pick_title, g_pick_orig;
static std::vector<std::pair<std::string, std::string>> g_pick_opts;   // (存值, 显示名)
static void render_picker();
static void render_settings();
static void setting_apply(const std::string &key, const std::string &value);
static void pick_open(int idx);

// WiFi 管理页的状态(实现在文件后半段的「WiFi 管理页」一节)。提到这里是因为
// status_left_text 要按它出键位提示,而那段在下面。
static bool g_wifi_saved_mode = false;   // false = 扫描列表, true = 已保存列表
static int g_wifi_sel = 0;
static int g_wifi_saved_sel = 0;
static std::vector<WifiNetwork> g_wifi_entries;
static std::vector<WifiSavedNetwork> g_wifi_saved_entries;
static std::string g_wifi_msg;           // 上一次操作的结果,空则显示当前连接状态
static bool g_wifi_pwd_open = false;     // 密码输入模式
static std::string g_wifi_pwd, g_wifi_pwd_ssid;
// 百度语音的 Key(听写用):值由本界面写进 ~/.typix-voice/config/,常驻的
// typix-voice-agent 读。编辑模式和 WiFi 密码那套一样逐键手敲。
static const char *k_baidu_keys[] = {"baidu_asr_api_key", "baidu_asr_secret_key"};
static const char *k_baidu_labels[] = {"百度 Api Key", "百度 Secret Key"};
static constexpr int k_baidu_key_count = 2;
static int g_baidu_sel = 0;      // 高亮到第几个 Key
static int g_baidu_edit = -1;    // -1 = 不在编辑;否则是正在编辑的那个 Key
static std::string g_baidu_buf;  // 编辑中的正文
static std::string g_xz_msg;     // 上一次操作的结果(已保存 / 写盘失败)
static void render_wifi();
static void wifi_begin();
static void wifi_key(int key);
static void render_xiaozhi();
static void xiaozhi_begin();
static void xiaozhi_key(int key);

static int tile_count() { return (int)g_apps.size() + 1; }

static std::string status_left_text() {
    if(!g_error.empty()) return g_error;
    if(g_pick_open) return "↑↓ 选择 · Enter 确定 · Esc 取消";
    if(g_move_mode) return "移动中 · ←→↑↓ 选位置 · Enter 放这 · Esc 取消";
    if(g_screen == Screen::Wifi) {
        if(g_wifi_pwd_open) return "键盘输入密码 · Enter 连接 · Esc 取消";
        if(g_wifi_saved_mode)
            return "↑↓ 选择 · Enter 连接 · d 删除 · c 重连 · x 断开 · Tab 切换 · Esc 返回";
        return "↑↓ 选择 · Enter 连接 · r 扫描 · Tab 切换 · Esc 返回";
    }
    if(g_screen == Screen::Xiaozhi) {
        if(g_baidu_edit >= 0) return "键盘输入 Key · Enter 保存 · Esc 取消";
        return "↑↓ 选择 · Enter 修改百度 Key · r 刷新 · Esc 返回";
    }
    if(g_screen == Screen::Settings) return "↑↓ 选择 · Enter 修改 · Esc 返回";
    std::string t = "←→↑↓ 选择 · Enter 启动";
    if(g_layout.page_count > 1)
        t += " · " + std::to_string(g_layout.page + 1) + "/" + std::to_string(g_layout.page_count);
    return t;
}

static void refresh_status_left() { set_status_left(status_left_text()); }

static void request_launch() {
    if(g_sel < 0 || g_sel >= (int)g_apps.size()) return;
    g_launch_request = g_apps[g_sel].path;
}

// ===========================================================================
// 图标顺序
// ===========================================================================
// 存 ~/.typix-launcher/app_order,一行一个 app 名。没列到的(新装的、改过名的)按名字序
// 接在后面 —— apps_scan 出来本来就是名字序,所以删掉这个文件就是「恢复按名字排」。

static void apply_app_order(std::vector<AppEntry> &apps) {
    const std::string raw = launcher_state_read("app_order");
    if(raw.empty()) return;

    std::vector<std::string> want;
    std::string cur;
    for(char c : raw) {
        if(c == '\n') {
            if(!cur.empty()) want.push_back(cur);
            cur.clear();
        } else if(c != '\r') {
            cur.push_back(c);
        }
    }
    if(!cur.empty()) want.push_back(cur);
    if(want.empty()) return;

    std::vector<AppEntry> out;
    std::vector<bool> used(apps.size(), false);
    for(const std::string &n : want) {
        for(size_t i = 0; i < apps.size(); ++i) {
            if(!used[i] && apps[i].name == n) {
                out.push_back(apps[i]);
                used[i] = true;
                break;
            }
        }
    }
    for(size_t i = 0; i < apps.size(); ++i)
        if(!used[i]) out.push_back(apps[i]);
    apps.swap(out);
}

static void save_app_order() {
    std::string s;
    for(const AppEntry &a : g_apps) {
        s += a.name;
        s += '\n';
    }
    launcher_state_write("app_order", s);
}

// ===========================================================================
// 网格
// ===========================================================================

// 网格里最后一格固定是「设置」,不进 g_apps —— 它不是 ~/Apps 下的可执行文件,选了也不能
// exec 出去,只是换一页界面。所以格数 = app 数 + 1。
static int settings_tile_idx() { return (int)g_apps.size(); }

// 选中并触发一格:app 走启动流程,最后一格进设置页。
static void activate(int idx) {
    if(idx < 0 || idx >= tile_count()) return;
    g_sel = idx;
    g_error.clear();
    if(idx == settings_tile_idx()) {
        settings_begin();
        return;
    }
    request_launch();
}

static void tile_click_cb(lv_event_t *e) {
    // 滑完那一下抬手,CLICKED 还是会来(见 g_swipe_at 的注释),吃掉它。
    if(g_swipe_at && (uint32_t)(lv_tick_get() - g_swipe_at) < kSwipeClickGuardMs) return;
    lv_obj_t *tile = (lv_obj_t *)lv_event_get_current_target(e);
    int idx = (int)(intptr_t)lv_obj_get_user_data(tile);
    if(idx <= 0 || idx - 1 >= tile_count()) return;   // user_data 存的是 idx+1
    activate(idx - 1);
}

// 长按一格:把它拿起来进调整顺序模式。设置那格不参与排序(永远钉在最后),不响应。
static void tile_long_cb(lv_event_t *e) {
    // 手指是按下去就不动的才算「长按」。划过一下再按住不放,LVGL 照样会发长按事件,
    // 那其实是「滑了一页然后愣住」,不是要拿起这一格。
    if(lv_indev_get_press_moved(lv_indev_active())) return;
    lv_obj_t *tile = (lv_obj_t *)lv_event_get_current_target(e);
    int idx = (int)(intptr_t)lv_obj_get_user_data(tile) - 1;
    if(idx < 0 || idx >= (int)g_apps.size()) return;
    if(g_move_mode) return;
    g_sel = idx;
    g_move_from = idx;
    g_move_mode = true;
    g_error.clear();
    render();
}

// 回车落盘:把拿起来那一格搬到光标现在的位置上,中间那些整体让一格。
static void move_commit() {
    const int last = (int)g_apps.size() - 1;
    int to = g_sel;
    if(to > last) to = last;
    if(to < 0) to = 0;
    if(to != g_move_from && g_move_from >= 0 && g_move_from <= last) {
        AppEntry a = g_apps[(size_t)g_move_from];
        g_apps.erase(g_apps.begin() + g_move_from);
        g_apps.insert(g_apps.begin() + to, a);
        save_app_order();
    }
    g_move_mode = false;
    g_sel = to;
    render();
}

static void move_cancel() {
    g_move_mode = false;
    g_sel = g_move_from;
    render();
}

// 一格 = 反色底(选中时)+ 大图标 + 名字。框本身就是触摸的落点,不用再往上找祖先。
static void draw_tile(int x, int y, int idx, bool selected) {
    const bool is_settings = idx == settings_tile_idx();
    const char *icon = is_settings ? LV_SYMBOL_SETTINGS : g_apps[idx].icon.c_str();
    const char *name_text = is_settings ? "设置" : g_apps[idx].name.c_str();

    lv_obj_t *tile = box_raw(g_root, x, y, g_layout.cell_w, g_layout.cell_h, selected);
    lv_obj_set_user_data(tile, (void *)(intptr_t)(idx + 1));
    lv_obj_add_flag(tile, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(tile, tile_click_cb, LV_EVENT_CLICKED, nullptr);
    lv_obj_add_event_cb(tile, tile_long_cb, LV_EVENT_LONG_PRESSED, nullptr);

    // 手里拿着的那一格:选中态本来就是反色,再套一圈强调色粗边 —— 一屏里只有它长这样。
    if(g_move_mode && idx == g_sel) {
        lv_obj_set_style_border_width(tile, 6, 0);
        lv_obj_set_style_border_color(tile, g_theme.accent, 0);
    }

    int inner_w = g_layout.cell_w - 8;
    int inner_h = g_layout.cell_h - 8;

    lv_color_t ink = selected ? g_theme.bg : g_theme.fg;

    // 图标 + 名字当成一整块竖向居中,别让下面空出一大截
    int icon_h = tile_icon_h();
    int name_h = ui_line_h() + 2;
    int gap = ui_px(8);
    int top = (inner_h - (icon_h + gap + name_h)) / 2;
    if(top < 0) top = 0;

    // 图标框:自己一个无样式容器,center_ink 才能在框内居中而不是整格居中。
    // 里面的东西一律去掉 CLICKABLE —— LVGL 的命中测试会先落到能点的最上层对象上,
    // 标签默认是可点的,留着的话点击会被标签吃掉,回调永远轮不到格子。
    lv_obj_t *icon_box = lv_obj_create(tile);
    lv_obj_remove_style_all(icon_box);
    lv_obj_remove_flag(icon_box, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(icon_box, 0, top);
    lv_obj_set_size(icon_box, inner_w, icon_h);
    lv_obj_t *sym = lv_label_create(icon_box);
    lv_obj_remove_flag(sym, LV_OBJ_FLAG_CLICKABLE);
    lv_label_set_text(sym, icon);
    lv_obj_set_style_text_font(sym, g_icon_font, 0);
    lv_obj_set_style_text_color(sym, ink, 0);
    center_ink(sym, inner_w, icon);

    lv_obj_t *name = label_raw(tile, name_text, 0, top + icon_h + gap, inner_w, name_h);
    lv_obj_remove_flag(name, LV_OBJ_FLAG_CLICKABLE);
    lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(name, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(name, ink, 0);
}

// 标题 / 右上角日期 / 分隔线:网格和设置两页共用,只有标题字不同。
static void draw_chrome(const std::string &title_text) {
    lv_obj_t *title = label_raw(g_root, title_text, ui_px(24), title_y(), 420, title_h());
    lv_obj_set_style_text_color(title, g_theme.heading, 0);

    char datebuf[64];
    time_t now = time(nullptr);
    tm local {};
    localtime_r(&now, &local);
    strftime(datebuf, sizeof(datebuf), "%m月%d日", &local);
    lv_obj_t *date = label_raw(g_root, datebuf, screen_w() - ui_px(24) - 420, title_y(), 420, title_h());
    lv_obj_set_style_text_align(date, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_color(date, g_theme.muted, 0);

    lv_obj_t *sep = lv_obj_create(g_root);
    lv_obj_remove_style_all(sep);
    lv_obj_set_pos(sep, ui_px(24), title_line_y());
    lv_obj_set_size(sep, screen_w() - ui_px(48), 1);
    lv_obj_set_style_bg_color(sep, g_theme.fg, 0);
    lv_obj_set_style_bg_opa(sep, LV_OPA_40, 0);
}

static void render_grid() {
    g_layout = layout_for(tile_count(), g_sel);
    load_icon_font();
    draw_chrome("启动器");

    // 目录空的时候提示一句。设置那格照画(还想改字号主题就得进得去),所以提示贴着
    // band 底部摆,别压到瓷砖上。
    if(g_apps.empty()) {
        int cy = chrome_bottom() - ui_line_h() - ui_px(16);
        lv_obj_t *empty =
            label_raw(g_root, "把可执行文件放进 ~/Apps", 0, cy, screen_w(), ui_line_h() + 2);
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(empty, g_theme.muted, 0);
    }

    int first = g_layout.page * g_layout.per_page;
    for(int slot = 0; slot < g_layout.per_page; ++slot) {
        int idx = first + slot;
        if(idx >= tile_count()) break;
        int col = slot % g_layout.cols, row = slot / g_layout.cols;
        if(row >= g_layout.rows) break;
        draw_tile(g_layout.grid_x + col * (g_layout.cell_w + g_layout.gap),
                  g_layout.grid_y + row * (g_layout.cell_h + g_layout.gap), idx, idx == g_sel);
    }

    draw_status_bar("", false, main_status_text());
    refresh_status_left();
}

static void render() {
    // 整屏重画:控件数就这些,重画比跟踪一堆指针的失效情况省心。浮层挂在同一个层上,
    // 一并作废(进到这儿时它们本来就是关着的)。
    lv_obj_clean(g_root);
    g_status = nullptr;
    g_status_right = nullptr;
    g_power_dlg = nullptr;
    g_osd = nullptr;
    g_osd_fill = nullptr;
    g_osd_pct = nullptr;
    // 小智浮层挂在同一个层上,已被上面那刀删掉;模块自己用 lv_obj_null_on_delete
    // 盯着句柄,所以这儿不用管它。

    if(g_screen == Screen::Settings) render_settings();
    else if(g_screen == Screen::Wifi) render_wifi();
    else if(g_screen == Screen::Xiaozhi) render_xiaozhi();
    else render_grid();

    // 浮层最后画,保证在最上层
    if(g_pick_open) render_picker();
}

// 主题 / 界面字 / 字号改完之后重来一遍:样式重设、字体重装、整屏重画。
static void reload_ui() {
    apply_theme_values();
    load_fonts();
    apply_style();
    render();
}

static void move_sel(int delta) {
    int hi = tile_count() - 1;
    // 「移动中」不能挪到设置那格上 —— 它不在排序里,永远钉在最后。
    if(g_move_mode && (int)g_apps.size() - 1 < hi) hi = (int)g_apps.size() - 1;
    if(hi < 0) hi = 0;
    int v = g_sel + delta;
    if(v < 0) v = 0;
    if(v > hi) v = hi;
    if(v == g_sel) return;
    g_sel = v;
    g_error.clear();
    render();
}

// 触摸手势:上下左右滑都是翻页,选中项跟着走一整页(move_sel(±每页数))。上下滑原来
// 什么都不做、只在下面记一笔(防「手指打个弯 → 抬手 = 点了这一格 → 顺手把 app 启了」),
// 既然要派活就干脆和左右滑同粒度 —— 竖着划是这台机器上更顺手的那个方向。
// 「移动中」时滑的是手里那一格,一次挪一格:拎着东西还整页跳,看不清落点。
static void grid_gesture_cb(lv_event_t *e) {
    if(g_screen != Screen::Grid || g_pick_open || g_power_dlg) return;
    g_swipe_at = lv_tick_get();
    const int step = g_move_mode ? 1 : (g_layout.per_page > 0 ? g_layout.per_page : 1);
    switch(lv_indev_get_gesture_dir(lv_indev_active())) {
        case LV_DIR_LEFT:
        case LV_DIR_TOP: move_sel(step); break;
        case LV_DIR_RIGHT:
        case LV_DIR_BOTTOM: move_sel(-step); break;
        default: break;
    }
}

// ===========================================================================
// 小智(语音助手)状态:读 daemon 写在 ~/.typix-voice/state/ 下的文件
// ===========================================================================
// 两边只能靠文件说话 —— launcher 不常驻,exec 成 app 就没了,任何常驻连接都会在切换
// app 时断掉。约定见 voice-agent 的 store.h:~/.typix-voice/state/<key> 由 daemon 写
// (状态、激活码、pid),~/.typix-voice/config/<key> 由本界面写。这里只读 state/。
// 读法在共用的 voice_overlay 里(13 个 app 一份),小智页直接用它的 state()/daemon_alive()。

// ===========================================================================
// 百度语音的 Key:由本界面写进 ~/.typix-voice/config/,常驻的 typix-voice-agent 读
// ===========================================================================
// 每个 Key 一个文件,文件名就是 key(config_get/config_set 的约定,见 voice-agent/src/
// store.cpp)。以前这些设置在日记的设置页(voice_asr_service + 两个 Key),现在语音统一
// 走百度,服务选择那一项没了,Key 搬到上面小智页的状态变量里。
static std::string baidu_config_dir() {
    const char *home = getenv("HOME");
    if(!home || !*home) home = "/home/ywz";
    return std::string(home) + "/.typix-voice/config";
}

static std::string baidu_key_path(const char *key) {
    return baidu_config_dir() + "/" + key;
}

static std::string baidu_key_value(const char *key) {
    return trim_copy(read_whole_file(baidu_key_path(key)));
}

static bool baidu_key_save(const char *key, const std::string &value) {
    // config/ 和 state/ 都由 daemon 建,但用户可能在 daemon 起来之前就先设 Key,
    // 所以这里自己补一下目录(已存在时 mkdir 返回 EEXIST,忽略即可)。
    const std::string dir = baidu_config_dir();
    const size_t slash = dir.find_last_of('/');
    if(slash != std::string::npos) mkdir(dir.substr(0, slash).c_str(), 0755);
    mkdir(dir.c_str(), 0755);
    const std::string path = baidu_key_path(key);
    const bool ok = safe_write_file(path, value);
    // 这是密钥,别跟着 umask 变成 0644 —— safe_write_file 建的是普通文件权限,
    // 这里收紧成只有本人可读(daemon 也以同一个用户跑,读得到)。
    if(ok) chmod(path.c_str(), 0600);
    return ok;
}

// ===========================================================================
// 设置页(网格最后一格「设置」进来)
// ===========================================================================
// 八行:界面字体 / 界面字号 / 主题 / 图标排列 / 自动关屏 / 音乐后台播放 / WiFi
// 管理 / 小智。前六行弹选项浮层,后两行各自进一个子页。主题、界面字号、自动关屏和
// 音乐后台播放跟 pjournal 共用一份(~/.pjournal-lvgl/settings/),字体和排列风格是
// 启动器独有的(~/.typix-launcher/)。
// 自动关屏的计时不在界面里:监督进程(main.cpp 的 run_supervisor)整场都活着,由它
// 读这个键、监听输入、灭/亮背光,所以所有 app 一起生效。音乐后台播放这个键由网易云
// 自己读(退出时决定要不要把播放交给后台进程),启动器只负责写。
//
// 交互照 pjournal 的设置页:一列「标签: 值」,Enter 弹选项浮层。浮层是「边看边生效」的
// —— ↑↓ 一移动就当场应用,主题/字号立刻变,不用先退出来看效果;Enter 定稿,Esc 把打开
// 时记下的原值还回去。

struct SetItem {
    const char *key;
    const char *label;
};

static const SetItem k_set_items[] = {
    {"font", "界面字体"},
    {"size", "界面字号"},
    {"theme", "主题"},
    {"style", "图标排列"},
    {"screen_off", "自动关屏"},
    {"music_bg", "音乐后台播放"},
    {"wifi_power", "WiFi 开关"},
    {"wifi", "WiFi 管理"},
    {"xz", "小智"},
};
static constexpr int k_set_item_count = (int)(sizeof(k_set_items) / sizeof(k_set_items[0]));

static int g_set_sel = 0;
static int g_set_scroll = 0;

// 只留文件名:字体路径动辄六七十个字符,整行放不下也没人爱看。
static std::string base_name(const std::string &path) {
    size_t slash = path.rfind('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

static std::string setting_current(const std::string &key) {
    if(key == "font") return ui_font_path();
    if(key == "size") return std::to_string(g_settings.ui_font_size());
    if(key == "theme") return g_settings.theme();
    if(key == "style") return g_icon_style;
    // 0 = 永不关屏。没设过也是 0,和这次加功能之前的行为一致。
    if(key == "screen_off") return g_settings.get("screen_off_minutes", "0");
    if(key == "music_bg") return g_settings.get("music_background", "0");
    if(key == "wifi_power") return g_wifi.powered() ? "1" : "0";
    return std::string();
}

static std::string setting_display(const std::string &key) {
    if(key == "font") {
        std::string p = ui_font_path();
        return p.empty() ? "(找不到字体)" : base_name(p);
    }
    if(key == "size") return std::to_string(g_settings.ui_font_size());
    if(key == "theme") return theme_def(g_settings.theme())->label;
    if(key == "style") return icon_style_def()->label;
    if(key == "screen_off") {
        int minutes = atoi(g_settings.get("screen_off_minutes", "0").c_str());
        return minutes > 0 ? std::to_string(minutes) + " 分钟" : std::string("永不关屏");
    }
    if(key == "music_bg") return g_settings.get("music_background", "0") == "1" ? "开" : "关";
    if(key == "wifi_power") {
        if(!g_wifi.power_control_available()) return "不支持";
        return g_wifi.powered() ? "开" : "关";
    }
    if(key == "wifi") {
        const WifiStatus &st = wifi_status_cached();
        return st.connected ? ("已连接 " + st.ssid) : std::string("未连接");
    }
    if(key == "xz") {
        if(!voice_overlay::daemon_alive()) return "服务未运行";
        std::string code = voice_overlay::state("activation_code");
        if(!code.empty()) return "未激活 " + code;
        std::string st = voice_overlay::state("status");
        return st.empty() ? std::string("未连接小智") : st;
    }
    return std::string();
}

// 候选值 (存值, 显示名)。界面字体只列认下中文的 —— 挑一个没有汉字的字体等于把整个界面
// 变成豆腐,列表里干脆不给这个选项(ui_font_path 也是同一条守则)。
static std::vector<std::pair<std::string, std::string>> setting_options(const std::string &key) {
    std::vector<std::pair<std::string, std::string>> o;
    if(key == "font") {
        for(const auto &f : g_fonts.fonts())
            if(g_fonts.supports_cjk(f.path)) o.push_back({f.path, f.name});
    } else if(key == "size") {
        // 和 pjournal 的界面字号同一档范围:再小状态栏读不清,再大 768 高的屏摆不下
        for(int n = 24; n <= 60; n += 2) o.push_back({std::to_string(n), std::to_string(n)});
    } else if(key == "theme") {
        for(const ThemeDef &t : k_themes) o.push_back({t.id, t.label});
    } else if(key == "style") {
        for(const IconStyleDef &s : k_icon_styles) o.push_back({s.id, s.label});
    } else if(key == "screen_off") {
        o.push_back({"1", "1 分钟"});
        o.push_back({"5", "5 分钟"});
        o.push_back({"10", "10 分钟"});
        o.push_back({"20", "20 分钟"});
        o.push_back({"30", "30 分钟"});
        o.push_back({"0", "永不关屏"});
    } else if(key == "music_bg") {
        o.push_back({"1", "开"});
        o.push_back({"0", "关"});
    } else if(key == "wifi_power") {
        // 没有 rkwifi 掉电口的机器不给这个开关,列表为空,点了也没反应
        if(g_wifi.power_control_available()) {
            o.push_back({"1", "开"});
            o.push_back({"0", "关"});
        }
    }
    return o;
}

static void setting_apply(const std::string &key, const std::string &value) {
    if(key == "theme" || key == "size") {
        // 和 pjournal 读同一份设置:改完那边也是这个主题/字号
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
    if(key == "style") {
        g_icon_style = value;
        launcher_state_write("icon_style", value);
        render();   // 设置页里看不出排列变化,回到网格才是新的
        return;
    }
    if(key == "screen_off") {
        // 计时在监督进程里(见 main.cpp),它每秒重读这个文件,所以这边写完就生效,
        // 正在跑的 app 也不用重启。
        g_settings.set("screen_off_minutes", value);
        render();
        return;
    }
    if(key == "music_bg") {
        // 网易云每次退出时才读这个键,所以同样是写完就生效,不用重启启动器。
        g_settings.set("music_background", value);
        render();
    }
    if(key == "wifi_power") {
        std::string msg;
        const bool on = value == "1";
        if(g_wifi.set_power(on, msg)) {
            g_settings.set("wifi_power", value);
            wifi_status_invalidate();
        }
        render();
    }
}

// 「WiFi 管理」和「小智」不是选项浮层,是子页;其余六行才是弹浮层选值。
static void setting_activate(int idx) {
    if(idx < 0 || idx >= k_set_item_count) return;
    std::string key = k_set_items[idx].key;
    if(key == "wifi") {
        wifi_begin();
        return;
    }
    if(key == "xz") {
        xiaozhi_begin();
        return;
    }
    pick_open(idx);
}

static void pick_open(int idx) {
    if(idx < 0 || idx >= k_set_item_count) return;
    const SetItem &it = k_set_items[idx];
    std::vector<std::pair<std::string, std::string>> opts = setting_options(it.key);
    if(opts.empty()) return;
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
    g_pick_open = false;
    render();
}

// Esc:把浮层里预览过的值换回打开时那个,别让「看一眼」变成真改了设置。
static void pick_close_restore() {
    std::string cur = (g_pick_sel >= 0 && g_pick_sel < (int)g_pick_opts.size())
                          ? g_pick_opts[g_pick_sel].first
                          : std::string();
    g_pick_open = false;
    if(cur != g_pick_orig) setting_apply(g_pick_key, g_pick_orig);
    else render();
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

static void pick_row_cb(lv_event_t *e) {
    lv_obj_t *row = (lv_obj_t *)lv_event_get_current_target(e);
    int idx = (int)(intptr_t)lv_obj_get_user_data(row);
    if(idx <= 0 || idx - 1 >= (int)g_pick_opts.size()) return;
    g_pick_sel = idx - 1;
    g_pick_open = false;
    setting_apply(g_pick_key, g_pick_opts[g_pick_sel].first);   // 内部会重画
}

static void setting_row_cb(lv_event_t *e) {
    lv_obj_t *row = (lv_obj_t *)lv_event_get_current_target(e);
    int idx = (int)(intptr_t)lv_obj_get_user_data(row);
    if(idx <= 0 || idx - 1 >= k_set_item_count) return;
    g_set_sel = idx - 1;
    setting_activate(g_set_sel);
}

static void render_settings() {
    draw_chrome("设置");

    // 行数按剩下多少高实算,别写死 —— 界面字号拉满时四行也能撑出屏幕。
    int row_h = ui_px(64);
    int top = grid_band_top();
    int vis = (chrome_bottom() - top) / row_h;
    if(vis < 1) vis = 1;
    if(g_set_sel < g_set_scroll) g_set_scroll = g_set_sel;
    if(g_set_sel >= g_set_scroll + vis) g_set_scroll = g_set_sel - vis + 1;
    if(g_set_scroll < 0) g_set_scroll = 0;

    int x = ui_px(24);
    int w = screen_w() - ui_px(48);
    int inner_h = row_h - ui_px(8) - 8;   // 减去行间距和 box_raw 的上下内边距
    int ly = (inner_h - ui_line_h()) / 2;
    if(ly < 0) ly = 0;
    for(int i = 0; i < vis && g_set_scroll + i < k_set_item_count; ++i) {
        int idx = g_set_scroll + i;
        bool sel = idx == g_set_sel;
        lv_obj_t *row = box_raw(g_root, x, top + i * row_h, w, row_h - ui_px(8), sel);
        lv_obj_set_user_data(row, (void *)(intptr_t)(idx + 1));
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(row, setting_row_cb, LV_EVENT_CLICKED, nullptr);
        lv_obj_t *t = label_raw(row,
                                std::string(k_set_items[idx].label) + ":  " +
                                    setting_display(k_set_items[idx].key),
                                ui_px(10), ly, w - ui_px(32), ui_line_h() + 2);
        lv_obj_remove_flag(t, LV_OBJ_FLAG_CLICKABLE);
        lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_color(t, sel ? g_theme.bg : g_theme.fg, 0);
    }

    draw_status_bar("", false, main_status_text());
    refresh_status_left();
}

static void render_picker() {
    int total = (int)g_pick_opts.size();
    if(total == 0) return;

    // 行高、边距、宽高全跟着界面字号走。字号拉到 60 时八行能撑到屏幕外,所以可见行数
    // 按剩下多少高反推着砍,不写死。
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
        lv_obj_add_flag(r, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(r, pick_row_cb, LV_EVENT_CLICKED, nullptr);
        int ly = (row_h - ui_px(6) - 8 - lh) / 2;
        if(ly < 0) ly = 0;
        lv_obj_t *l = label_raw(r, g_pick_opts[oi].second, ui_px(8), ly, row_w - ui_px(16), lh + 2);
        lv_obj_remove_flag(l, LV_OBJ_FLAG_CLICKABLE);
        lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
        if(sel) lv_obj_set_style_text_color(l, g_theme.bg, 0);
    }
    lv_obj_move_foreground(p);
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
        g_screen = Screen::Grid;
        render();
        return;
    }
    if(key == KEY_UP || key == 'k') { settings_move(-1); return; }
    if(key == KEY_DOWN || key == 'j') { settings_move(1); return; }
    if(key == '\n' || key == '\r' || key == KEY_RIGHT) setting_activate(g_set_sel);
}

static void pick_key(int key) {
    if(key == 27 || key == 'q' || key == 'Q') { pick_close_restore(); return; }
    if(key == '\n' || key == '\r' || key == KEY_RIGHT) { pick_close_keep(); return; }
    if(key == KEY_UP || key == 'k') { pick_move(-1); return; }
    if(key == KEY_DOWN || key == 'j') { pick_move(1); return; }
}

static void settings_begin() {
    osd_hide();   // 两个浮层别叠着
    g_screen = Screen::Settings;
    g_set_sel = 0;
    g_set_scroll = 0;
    g_pick_open = false;
    render();
}

// ===========================================================================
// WiFi 管理页(设置页里「WiFi 管理」进来)
// ===========================================================================
// 底层是 pjournal 那份 wifi_manager(g_wifi,整份编进本工程),一行没改。和 pjournal 的
// WiFi 页(:4621 render_wifi)比,只差在输入:那边是 LVGL textarea + fcitx5 输入法,
// 启动器没有输入法,密码靠实体键盘直接打 —— linux_input.cpp 已经把 HID 转成 ASCII
// 字符送进 app_ui_handle_key,这里自己收字符、自己画掩码。

// wpa_cli 的 flags 形如 "[WPA2-PSK-CCMP][ESS]";开放网络只有 "[ESS]"。
static bool wifi_is_open(const std::string &flags) {
    return flags.find("WPA") == std::string::npos && flags.find("WEP") == std::string::npos &&
           flags.find("PSK") == std::string::npos;
}

// 一个 AP 的 2.4G/5G 是两条独立 scan_result(同 SSID 不同 BSSID),列出来一半是重复项。
// 按 SSID 合并,留信号最强那条。
static void wifi_dedupe(std::vector<WifiNetwork> &nets) {
    std::vector<WifiNetwork> out;
    for(const WifiNetwork &n : nets) {
        bool merged = false;
        for(WifiNetwork &o : out) {
            if(o.ssid != n.ssid) continue;
            merged = true;
            if(atoi(n.signal.c_str()) > atoi(o.signal.c_str())) {
                o.bssid = n.bssid;
                o.frequency = n.frequency;
                o.signal = n.signal;
                o.flags = n.flags;
            }
            break;
        }
        if(!merged) out.push_back(n);
    }
    std::sort(out.begin(), out.end(), [](const WifiNetwork &a, const WifiNetwork &b) {
        return atoi(a.signal.c_str()) > atoi(b.signal.c_str());
    });
    nets.swap(out);
}

// select_network 只是让 wpa_supplicant 去关联,IP 还得自己讨一次 —— 和 connect_psk
// 里那步一样。dhcpcd -n 会一直等到拿到租约,必须封顶:这是主线程,无限等就是界面冻死。
static void wifi_dhcp() {
    process::run_capture({"dhcpcd", "-n", g_settings.wlan_interface()}, 45000);
}

static void wifi_reload_saved() {
    g_wifi_saved_entries = g_wifi.list_networks();
    if(g_wifi_saved_sel >= (int)g_wifi_saved_entries.size())
        g_wifi_saved_sel = (int)g_wifi_saved_entries.size() - 1;
    if(g_wifi_saved_sel < 0) g_wifi_saved_sel = 0;
}

// wpa_cli scan 是异步的:发完命令立刻取 scan_results 拿到的是上一次的缓存,所以中间要
// 等扫描落地。这 1.2s 屏幕上一直挂着「扫描中…」,不是静默卡死。
static void wifi_rescan() {
    if(g_screen != Screen::Wifi) return;
    g_wifi_msg = "扫描中…";
    render();
    lv_refr_now(NULL);   // 先把这一帧真推上屏,再进阻塞调用
    usleep(1200000);
    g_wifi_entries = g_wifi.scan();
    wifi_dedupe(g_wifi_entries);
    if(g_wifi_sel >= (int)g_wifi_entries.size()) g_wifi_sel = (int)g_wifi_entries.size() - 1;
    if(g_wifi_sel < 0) g_wifi_sel = 0;
    g_wifi_msg = g_wifi_entries.empty() ? "没有扫描到网络,按 r 重试" : std::string();
    render();
}

// 连接一个需要密码/不需要密码的网络,并等地址。返回后把结果写进 g_wifi_msg。
static void wifi_connect(const std::string &ssid, const std::string &password) {
    g_wifi_pwd_open = false;
    g_wifi_msg = "正在连接 " + ssid + "…";
    render();
    lv_refr_now(NULL);
    std::string m;
    g_wifi.connect_psk(ssid, password, m);   // 内部含 dhcpcd,最长 45s
    wifi_status_invalidate();
    g_wifi_pwd.clear();
    g_wifi_msg = m;
    wifi_reload_saved();
    render();
}

// 已保存过的 SSID 直接按 id 选,别再 add_network 出一条重复的。
static bool wifi_find_saved(const std::string &ssid, std::string &id) {
    g_wifi_saved_entries = g_wifi.list_networks();
    for(const WifiSavedNetwork &n : g_wifi_saved_entries)
        if(n.ssid == ssid) {
            id = n.id;
            return true;
        }
    return false;
}

// 选中一个已保存的网络并等地址(扫描页里点已保存过的 SSID 也走这条)。
static void wifi_use_saved(const std::string &id, const std::string &ssid) {
    std::string m;
    g_wifi.select_network(id, m);
    wifi_status_invalidate();
    g_wifi_msg = "正在连接 " + ssid + "…";
    render();
    lv_refr_now(NULL);
    wifi_dhcp();
    wifi_status_invalidate();
    g_wifi_msg = wifi_status_cached().connected ? ("已连接 " + ssid) : m;
    render();
}

static void wifi_row_cb(lv_event_t *e) {
    lv_obj_t *row = (lv_obj_t *)lv_event_get_current_target(e);
    int idx = (int)(intptr_t)lv_obj_get_user_data(row);
    if(idx <= 0) return;
    if(g_wifi_saved_mode) g_wifi_saved_sel = idx - 1;
    else g_wifi_sel = idx - 1;
    wifi_key('\n');
}

static void wifi_tab_cb(lv_event_t *e) {
    lv_obj_t *tab = (lv_obj_t *)lv_event_get_current_target(e);
    bool saved = (int)(intptr_t)lv_obj_get_user_data(tab) != 0;
    if(g_wifi_saved_mode == saved) return;
    g_wifi_saved_mode = saved;
    g_wifi_msg.clear();
    if(saved) {
        wifi_reload_saved();
        render();
        return;
    }
    if(g_wifi_entries.empty()) wifi_rescan();   // 内部会 render
    else render();
}

static void render_wifi() {
    draw_chrome("WiFi 管理");
    const WifiStatus &st = wifi_status_cached();

    const int x = ui_px(24);
    const int w = screen_w() - ui_px(48);
    const int lh = ui_line_h();
    int y = grid_band_top();

    // ---- 密码输入:整页只有标题 + 一个输入框,不打列表 ----
    if(g_wifi_pwd_open) {
        lv_obj_t *head = label_raw(g_root, "连接到 " + g_wifi_pwd_ssid, x, y, w, lh + 2);
        lv_obj_set_style_text_color(head, g_theme.heading, 0);
        y += lh + ui_px(16);

        int row_h = ui_px(64);
        lv_obj_t *field = box_raw(g_root, x, y, w, row_h, true);
        std::string mask;
        for(size_t i = 0; i < g_wifi_pwd.size(); ++i) mask += "●";
        lv_obj_t *txt = label_raw(field, mask, ui_px(12), (row_h - 8 - lh) / 2, w - ui_px(40),
                                  lh + 2);
        if(mask.empty()) {
            lv_label_set_text(txt, "在此输入密码");
            lv_obj_set_style_text_color(txt, g_theme.muted, 0);
        } else {
            lv_obj_set_style_text_color(txt, g_theme.bg, 0);
        }
        lv_label_set_long_mode(txt, LV_LABEL_LONG_DOT);
        lv_obj_remove_flag(txt, LV_OBJ_FLAG_CLICKABLE);
        y += row_h + ui_px(20);

        lv_obj_t *hint =
            label_raw(g_root, "实体键盘直接输入 · 退格删除\nEnter 连接 · Esc 取消", x, y, w,
                      lh * 2 + ui_px(6));
        lv_obj_set_style_text_color(hint, g_theme.muted, 0);

        draw_status_bar("", false, main_status_text());
        refresh_status_left();
        return;
    }

    // ---- 当前状态 / 上一次操作结果 ----
    std::string head;
    if(!g_wifi_msg.empty()) head = g_wifi_msg;
    else if(st.connected) head = "已连接 " + st.ssid + (st.ip.empty() ? "" : "  " + st.ip);
    else head = st.state.empty() ? std::string("未连接") : st.state;
    lv_obj_t *hl = label_raw(g_root, head, x, y, w, lh + 2);
    lv_obj_set_style_text_color(hl, st.connected ? g_theme.fg : g_theme.muted, 0);
    y += lh + ui_px(12);

    // ---- 两个 tab:扫描 / 已保存 ----
    static const char *k_tabs[2] = {"扫描网络", "已保存"};
    const int tab_w = ui_px(180);
    const int tab_h = ui_px(42);
    for(int i = 0; i < 2; ++i) {
        bool on = g_wifi_saved_mode == (i == 1);
        lv_obj_t *tb = box_raw(g_root, x + i * (tab_w + ui_px(10)), y, tab_w, tab_h, on);
        lv_obj_set_user_data(tb, (void *)(intptr_t)(i + 1));
        lv_obj_add_flag(tb, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(tb, wifi_tab_cb, LV_EVENT_CLICKED, nullptr);
        lv_obj_t *t = label_raw(tb, k_tabs[i], ui_px(6), (tab_h - 8 - lh) / 2, tab_w - ui_px(24),
                                lh + 2);
        lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_remove_flag(t, LV_OBJ_FLAG_CLICKABLE);
        if(on) lv_obj_set_style_text_color(t, g_theme.bg, 0);
    }
    y += tab_h + ui_px(12);

    // ---- 列表 ----
    const bool saved = g_wifi_saved_mode;
    const int total = saved ? (int)g_wifi_saved_entries.size() : (int)g_wifi_entries.size();
    const int sel = saved ? g_wifi_saved_sel : g_wifi_sel;

    int row_h = ui_px(52);
    if(row_h < lh + ui_px(16)) row_h = lh + ui_px(16);
    int vis = (chrome_bottom() - y) / row_h;
    if(vis < 1) vis = 1;

    if(total == 0) {
        lv_obj_t *t = label_raw(g_root, saved ? "没有已保存的网络" : "按 r 扫描周边网络", x,
                                y + ui_px(10), w, lh + 2);
        lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(t, g_theme.muted, 0);
    }

    // 选中项始终留在窗口里
    int start = 0;
    if(total > vis) {
        start = sel - vis / 2;
        if(start < 0) start = 0;
        if(start + vis > total) start = total - vis;
    }
    for(int i = 0; i < vis && start + i < total; ++i) {
        int idx = start + i;
        bool on = idx == sel;
        lv_obj_t *r = box_raw(g_root, x, y + i * row_h, w, row_h - ui_px(8), on);
        lv_obj_set_user_data(r, (void *)(intptr_t)(idx + 1));
        lv_obj_add_flag(r, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(r, wifi_row_cb, LV_EVENT_CLICKED, nullptr);

        std::string text;
        if(saved) {
            const WifiSavedNetwork &n = g_wifi_saved_entries[idx];
            text = n.id + "   " + n.ssid + "   " + n.flags;
        } else {
            const WifiNetwork &n = g_wifi_entries[idx];
            text = n.ssid + "   " + n.signal + "dBm   " + n.flags;
        }
        int ly = ((row_h - ui_px(8) - 8) - lh) / 2;
        if(ly < 0) ly = 0;
        lv_obj_t *t = label_raw(r, text, ui_px(10), ly, w - ui_px(32), lh + 2);
        lv_obj_remove_flag(t, LV_OBJ_FLAG_CLICKABLE);
        lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
        if(on) lv_obj_set_style_text_color(t, g_theme.bg, 0);
    }

    draw_status_bar("", false, main_status_text());
    refresh_status_left();
}

static void wifi_key(int key) {
    // 密码模式吃掉所有按键:字母在这里是密码的一部分,不是快捷键
    if(g_wifi_pwd_open) {
        if(key == 27) {
            g_wifi_pwd_open = false;
            g_wifi_pwd.clear();
            render();
            return;
        }
        if(key == '\n' || key == '\r') {
            wifi_connect(g_wifi_pwd_ssid, g_wifi_pwd);
            return;
        }
        if(key == 8 || key == 127) {
            if(!g_wifi_pwd.empty()) g_wifi_pwd.pop_back();
            render();
            return;
        }
        if(key >= 0x20 && key < 0x7f) {
            g_wifi_pwd.push_back((char)key);
            render();
        }
        return;
    }

    if(key == KEY_BACK_TO_LAUNCHER) {
        g_screen = Screen::Grid;
        g_wifi_msg.clear();
        render();
        return;
    }
    if(key == 27) {
        g_screen = Screen::Settings;
        g_wifi_msg.clear();
        render();
        return;
    }

    if(key == '\t' || key == KEY_LEFT || key == KEY_RIGHT) {
        g_wifi_saved_mode = !g_wifi_saved_mode;
        g_wifi_msg.clear();
        if(g_wifi_saved_mode) {
            wifi_reload_saved();
            render();
        } else if(g_wifi_entries.empty()) {
            wifi_rescan();   // 内部会 render
        } else {
            render();
        }
        return;
    }

    const int total = g_wifi_saved_mode ? (int)g_wifi_saved_entries.size()
                                        : (int)g_wifi_entries.size();
    int &sel = g_wifi_saved_mode ? g_wifi_saved_sel : g_wifi_sel;

    if(key == KEY_UP || key == 'k') {
        if(sel > 0) { --sel; g_wifi_msg.clear(); render(); }
        return;
    }
    if(key == KEY_DOWN || key == 'j') {
        if(sel + 1 < total) { ++sel; g_wifi_msg.clear(); render(); }
        return;
    }
    if(key == 'r' || key == 'R') {
        if(g_wifi_saved_mode) {
            wifi_reload_saved();
            g_wifi_msg = "已刷新";
            render();
        } else {
            wifi_rescan();
        }
        return;
    }
    if(key == 'x' || key == 'X') {
        std::string m;
        g_wifi.disconnect(m);
        wifi_status_invalidate();
        g_wifi_msg = m;
        render();
        return;
    }
    if(key == 'c' || key == 'C') {
        std::string m;
        g_wifi.reconnect(m);
        wifi_status_invalidate();
        g_wifi_msg = "正在重连…";
        render();
        lv_refr_now(NULL);
        wifi_dhcp();
        wifi_status_invalidate();
        g_wifi_msg = m;
        render();
        return;
    }
    if((key == 'd' || key == 'D') && g_wifi_saved_mode && sel >= 0 && sel < total) {
        std::string m;
        g_wifi.remove_network(g_wifi_saved_entries[sel].id, m);
        wifi_status_invalidate();
        g_wifi_msg = m;
        wifi_reload_saved();
        render();
        return;
    }
    if(key == '\n' || key == '\r') {
        if(total <= 0 || sel < 0 || sel >= total) return;
        if(g_wifi_saved_mode) {
            const WifiSavedNetwork &n = g_wifi_saved_entries[sel];
            wifi_use_saved(n.id, n.ssid);
            return;
        }
        const WifiNetwork &n = g_wifi_entries[sel];
        std::string id;
        if(wifi_find_saved(n.ssid, id)) {   // 已保存过:别再 add_network 出重复项
            wifi_use_saved(id, n.ssid);
            return;
        }
        if(wifi_is_open(n.flags)) {
            wifi_connect(n.ssid, "");
            return;
        }
        g_wifi_pwd_open = true;
        g_wifi_pwd.clear();
        g_wifi_pwd_ssid = n.ssid;
        g_wifi_msg.clear();
        render();
    }
}

static void wifi_begin() {
    osd_hide();   // 两个浮层别叠着
    g_screen = Screen::Wifi;
    g_wifi_saved_mode = false;
    g_wifi_sel = 0;
    g_wifi_saved_sel = 0;
    g_wifi_msg.clear();
    g_wifi_pwd_open = false;
    g_wifi_pwd.clear();
    wifi_status_invalidate();
    wifi_rescan();   // 内部会 render
}

// ===========================================================================
// 小智页(设置页里「小智」进来)
// ===========================================================================
// 只读:把 daemon 写下的状态摆出来。首次使用要看的就是那 6 位激活码 —— 拿去
// xiaozhi.me 输一次,这台设备就认得了。这一页不写任何东西;地址之类的配置留给
// config/ 那份约定,以后 MCP 接入点再接进来。

// 激活码要一眼看清:拿界面字体现开一个两倍正文字号的大号字体。FontManager 按
// (路径, 字号) 缓存,重复调只是查一次表(map),不重新解析字体文件。
static lv_font_t *voice_code_font() {
    std::string path = ui_font_path();
    if(!g_fonts.supports_cjk(path)) path = g_fonts.default_font_path();
    int size = g_settings.ui_font_size() * 2;
    if(size < 40) size = 40;
    return g_fonts.load(path, size);
}

static void render_xiaozhi() {
    draw_chrome("小智");

    const int x = ui_px(24);
    const int w = screen_w() - ui_px(48);
    const int lh = ui_line_h();
    const bool alive = voice_overlay::daemon_alive();
    std::string status = voice_overlay::state("status");
    if(!alive) status = "服务未运行";
    else if(status.empty()) status = "未连接小智";

    int y = grid_band_top();
    lv_obj_t *sl = label_raw(g_root, "状态:  " + status, x, y, w, lh + 2);
    lv_obj_set_style_text_color(sl, alive ? g_theme.fg : g_theme.muted, 0);
    y += lh + ui_px(10);

    // MCP 接入点是**另一条独立的链路**(设备当 server,让云侧反向来调本机的只读工具,
    // 见 voice-agent 的 mcp.cpp)。它连不连得上和语音那条没关系,所以单独占一行报。
    std::string mcp = voice_overlay::state("mcp");
    if(!alive) mcp = "服务未运行";
    else if(mcp.empty()) mcp = "未配置";
    lv_obj_t *ml = label_raw(g_root, "MCP 接入点:  " + mcp, x, y, w, lh + 2);
    lv_obj_set_style_text_color(ml, mcp == "已连接" ? g_theme.fg : g_theme.muted, 0);
    y += lh + ui_px(28);

    const std::string code = voice_overlay::state("activation_code");
    if(!code.empty()) {
        lv_obj_t *cap = label_raw(g_root, "激活码", x, y, w, lh + 2);
        lv_obj_set_style_text_align(cap, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(cap, g_theme.muted, 0);
        y += lh + ui_px(12);

        // 逐位隔开:念给家里人听、或者对着手机敲的时候好报一点
        std::string spaced;
        for(size_t i = 0; i < code.size(); ++i) {
            if(i) spaced += "  ";
            spaced += code[i];
        }
        lv_obj_t *big = label_raw(g_root, spaced, x, y, w, LV_SIZE_CONTENT);
        lv_obj_set_style_text_font(big, voice_code_font(), 0);
        lv_obj_set_style_text_align(big, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(big, g_theme.heading, 0);
        y += lv_font_get_line_height(voice_code_font()) + ui_px(18);

        lv_obj_t *hint = label_raw(g_root, "到 xiaozhi.me 输入此码激活", x, y, w, lh + 2);
        lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    } else {
        // 没有激活码:要么已经激活了,要么开机那次 OTA 还没回来(daemon 一起来就去问,
        // 慢的时候几秒)。分清楚,免得让刚激活完的人以为又掉了。
        std::string hint;
        if(!alive) hint = "语音服务没在跑,拿不到激活码";
        else if(status == "就绪") hint = "已激活 · 长按空格即可叫小智";
        else hint = "还没拿到激活码,稍等一会儿按 r 刷新";
        lv_obj_t *hl = label_raw(g_root, hint, x, y, w, lh + 2);
        lv_obj_set_style_text_color(hl, alive ? g_theme.fg : g_theme.muted, 0);
    }

    // ---- 百度语音的 Key(听写用)---------------------------------------------
    // 编辑模式下只画一个整宽输入框(抄 WiFi 密码那页),平时两行并排显示,值已设置
    // 就打码。这两个 Key 是给常驻 daemon 用的,app 侧只是长按空格时请它转写。
    y = chrome_bottom() - (lh + ui_px(6)) - 2 * ui_px(48) - (lh + ui_px(2)) - ui_px(10);
    if(y < grid_band_top()) y = grid_band_top();
    if(g_baidu_edit >= 0) {
        lv_obj_t *head = label_raw(g_root, k_baidu_labels[g_baidu_edit], x, y, w, lh + 2);
        lv_obj_set_style_text_color(head, g_theme.heading, 0);
        y += lh + ui_px(8);

        const int row_h = ui_px(56);
        lv_obj_t *field = box_raw(g_root, x, y, w, row_h, true);
        std::string mask;
        for(size_t i = 0; i < g_baidu_buf.size(); ++i) mask += "●";
        int ly = (row_h - 8 - lh) / 2;
        if(ly < 0) ly = 0;
        lv_obj_t *txt = label_raw(field, mask, ui_px(12), ly, w - ui_px(40), lh + 2);
        if(mask.empty()) {
            lv_label_set_text(txt, "在此输入 Key");
            lv_obj_set_style_text_color(txt, g_theme.muted, 0);
        } else {
            lv_obj_set_style_text_color(txt, g_theme.bg, 0);
        }
        lv_label_set_long_mode(txt, LV_LABEL_LONG_DOT);
        lv_obj_remove_flag(txt, LV_OBJ_FLAG_CLICKABLE);
    } else {
        lv_obj_t *cap = label_raw(g_root, "百度语音(长按空格听写)", x, y, w, lh + 2);
        lv_obj_set_style_text_color(cap, g_theme.heading, 0);
        y += lh + ui_px(6);
        for(int i = 0; i < k_baidu_key_count; ++i) {
            const std::string value = baidu_key_value(k_baidu_keys[i]);
            const bool sel = i == g_baidu_sel;
            const int row_h = ui_px(48);
            lv_obj_t *row = box_raw(g_root, x, y, w, row_h - ui_px(6), sel);
            int ly = (row_h - ui_px(6) - 8 - lh) / 2;
            if(ly < 0) ly = 0;
            lv_obj_t *t = label_raw(row,
                                    std::string(k_baidu_labels[i]) + ":  " +
                                        (value.empty() ? "未设置" : std::string("******")),
                                    ui_px(10), ly, w - ui_px(32), lh + 2);
            lv_obj_remove_flag(t, LV_OBJ_FLAG_CLICKABLE);
            lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
            lv_obj_set_style_text_color(
                t, sel ? g_theme.bg : (value.empty() ? g_theme.muted : g_theme.fg), 0);
            y += row_h;
        }
        const std::string note =
            g_xz_msg.empty() ? "没设 Key 时听写会回「请先设置百度Key」" : g_xz_msg;
        lv_obj_t *hl = label_raw(g_root, note, x, y, w, lh + 2);
        lv_obj_set_style_text_color(hl, g_theme.muted, 0);
    }

    draw_status_bar("", false, main_status_text());
    refresh_status_left();
}

static void xiaozhi_move(int delta) {
    int v = g_baidu_sel + delta;
    if(v < 0) v = 0;
    if(v >= k_baidu_key_count) v = k_baidu_key_count - 1;
    if(v == g_baidu_sel) return;
    g_baidu_sel = v;
    g_xz_msg.clear();
    render();
}

static void xiaozhi_key(int key) {
    // 编辑模式吃掉所有按键:字母/数字是 Key 的一部分,不是快捷键
    if(g_baidu_edit >= 0) {
        if(key == 27) {
            g_baidu_edit = -1;
            g_baidu_buf.clear();
            render();
            return;
        }
        if(key == '\n' || key == '\r') {
            const int i = g_baidu_edit;
            const bool ok = baidu_key_save(k_baidu_keys[i], g_baidu_buf);
            g_xz_msg = std::string(k_baidu_labels[i]) +
                       (ok ? " 已保存" : " 写盘失败:家目录不可写?");
            g_baidu_edit = -1;
            g_baidu_buf.clear();
            render();
            return;
        }
        if(key == 8 || key == 127) {
            if(!g_baidu_buf.empty()) g_baidu_buf.pop_back();
            render();
            return;
        }
        if(key >= 0x20 && key < 0x7f) {
            g_baidu_buf.push_back((char)key);
            render();
        }
        return;
    }

    if(key == 27 || key == KEY_BACK_TO_LAUNCHER) {
        g_screen = Screen::Settings;
        render();
        return;
    }
    if(key == KEY_UP || key == 'k') { xiaozhi_move(-1); return; }
    if(key == KEY_DOWN || key == 'j') { xiaozhi_move(1); return; }
    if(key == '\n' || key == '\r' || key == KEY_RIGHT) {
        g_baidu_edit = g_baidu_sel;
        g_baidu_buf = baidu_key_value(k_baidu_keys[g_baidu_sel]);  // 从已有的值上接着改
        g_xz_msg.clear();
        render();
        return;
    }
    // daemon 是另一个进程,状态随时在变 —— 重画一下就重新读一遍 state/ 下的文件
    if(key == 'r' || key == 'R') { render(); return; }
}

static void xiaozhi_begin() {
    osd_hide();   // 两个浮层别叠着
    g_baidu_edit = -1;
    g_baidu_buf.clear();
    g_xz_msg.clear();
    g_screen = Screen::Xiaozhi;
    render();
}

// ===========================================================================
// 电源菜单(顶排 ✕ 长按):与 pjournal 同一套交互,少一项「回到启动器」
// ===========================================================================

struct DlgLine {
    std::string text;
    bool muted;
};

// 屏中央的几行小对话框(电源菜单第二级确认)。宽高都跟着界面字号走,这样字号调到
// 60 也不会把底下两行挤出框外。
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

static const char *kPowerItems[] = {"关屏", "重启", "关机"};
static constexpr int kPowerItemCount = 3;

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
    int title_h = lh + 2;
    int row_h = lh + ui_px(4);
    // 提示拆成两行写死:连成一行的提示比框还宽,会被 LVGL 折行顶出边框
    int hint_h = title_h * 2;
    int inner_w = w - pad * 2 - 8;   // box_raw 左右各 4px 内边距
    int h = pad * 2 + title_h + gap + kPowerItemCount * row_h + gap + hint_h + 8;
    int x = (screen_w() - w) / 2;
    int y = (chrome_bottom() - h) / 2;

    lv_obj_t *dlg = box_raw(g_root, x, y, w, h, false);
    lv_obj_set_style_bg_color(dlg, g_theme.bg, 0);
    lv_obj_set_style_border_width(dlg, 2, 0);
    lv_obj_t *title = label_raw(dlg, "电源", pad, pad, inner_w, title_h);
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);

    int ry = pad + title_h + gap;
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

// 「关屏」是第一项,直接生效、不问第二遍 —— 它可逆,唤醒只要按顶排四个键里的任意
// 一个(在共用输入层判定,见 linux_input.cpp)。先重画再灭背光:黑屏期间看不见,但
// 唤醒以后要看到的是网格,不是刚才那个电源菜单。
//
// 重启/关机这一路:sync 是给文件系统看的,重启/关机前把写出去的东西真按进 eMMC。
// 普通用户没有 CAP_SYS_BOOT,/etc/sudoers.d 里给这两个命令开了 NOPASSWD;
// 规则没装上的话退回直调,至少 root 直接跑的时候能用。
static void power_execute() {
    int sel = g_power_sel;
    g_power_stage = 0;
    if(sel == 0) {
        render();
        backlight_toggle_power();
        return;
    }
    sync();
    system(sel == 1 ? "sudo -n /usr/bin/reboot 2>/dev/null || reboot"
                    : "sudo -n /usr/bin/poweroff 2>/dev/null || poweroff");
}

static void power_menu_key(int key) {
    // ✕ 再按一次就等于取消:浮层式交互,同一个键负责开关(两级都收)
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
        // 关屏不问第二遍,直接执行
        if(g_power_sel == 0) { power_execute(); return; }
        g_power_stage = 2;
        draw_power_menu();
    }
}

static void power_menu_begin() {
    osd_hide();   // 两个浮层别叠着
    g_power_stage = 1;
    g_power_sel = 0;
    draw_power_menu();
}

// ===========================================================================
// 「小智」浮层:长按空格 / 顶排 △ 那一下的可见反馈
// ===========================================================================
// 画法和状态机都在共用的 voice_overlay 里(pjournal 树 src/voice_overlay.cpp,13 个 app
// 一份)。launcher 这边只把自己的 root/字体/配色/尺寸过桥过去 —— 那些都是本文件的
// static,模块看不见。
static voice_overlay::Style launcher_voice_style() {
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
    // 电源菜单和选项浮层是全屏模态的,盖在它们上面只会显得乱 —— 等它们关了下一轮自己
    // 就会重画出来。
    st.blocked = [] { return g_power_stage != 0 || g_pick_open; };
    return st;
}

// ===========================================================================
// 背光 / 音量浮层(顶排 ◯/⬠;加 Ctrl = 音量):背光那半与 pjournal 逐字一致
// ===========================================================================

// 最低 5%:这台机器的背光是 raw PWM,又没有独立亮度键,调到全黑就再也摸不回来了。
static const int kBacklightLevels[] = {5, 10, 20, 30, 40, 50, 60, 70, 80, 90, 100};
static constexpr int kBacklightLevelCount =
    (int)(sizeof(kBacklightLevels) / sizeof(kBacklightLevels[0]));

static int g_osd_track_w = 0;
static int g_osd_bar_h = 0;

// 列表里显示的当前亮度:设过就用设置里的,没设过就现读硬件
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

// 边调边落盘:这样关机再开还是这一档。同一档就不写 —— 内核的自动重复会把按住不放
// 变成每秒二十几次按键,每次都落一次盘就太浪费闪存了。
static void backlight_osd_apply(int idx) {
    if(idx < 0) idx = 0;
    if(idx >= kBacklightLevelCount) idx = kBacklightLevelCount - 1;
    if(g_settings.backlight_percent() == kBacklightLevels[idx]) return;
    g_settings.set("backlight", std::to_string(kBacklightLevels[idx]));
    backlight_set_percent(kBacklightLevels[idx]);
}

static constexpr uint32_t kOsdMs = 1600;

static void osd_hide() {
    g_osd_until = 0;
    if(g_osd) {
        lv_obj_delete(g_osd);
        g_osd = nullptr;
    }
    g_osd_fill = nullptr;
    g_osd_pct = nullptr;
}

// 每次按键整块重画:控件就这几个,重画比跟踪一堆指针的失效情况省心。
// 背光和音量共用这同一块浮层(同一时刻只该有一个),所以标题和百分比都从外面传进来。
static void draw_osd(const char *title, int pct) {
    if(g_osd) {
        lv_obj_delete(g_osd);
        g_osd = nullptr;
    }
    g_osd_fill = nullptr;
    g_osd_pct = nullptr;

    int w = ui_px(300);
    if(w < 240) w = 240;
    if(w > screen_w() - ui_px(40)) w = screen_w() - ui_px(40);
    int pad = ui_px(12);
    int lh = ui_line_h();
    int title_h = lh + 2;
    int bar_h = ui_px(16);
    if(bar_h < 8) bar_h = 8;
    int gap = ui_px(10);
    // box_raw 自带 4px 内边距,子控件的坐标是相对内容区的,高度得把这 8px 算进去
    int h = pad * 2 + title_h + gap + bar_h + 8;

    int x = (screen_w() - w) / 2;
    int y = chrome_bottom() - h - ui_px(24);
    // 小智那块浮层也钉在底边。它挂着的时候往上让一让,两块别叠在一起。
    if(const int vh = voice_overlay::height()) y -= vh + ui_px(8);
    if(y < ui_px(8)) y = ui_px(8);

    lv_obj_t *osd = box_raw(g_root, x, y, w, h, false);
    lv_obj_set_style_bg_color(osd, g_theme.bg, 0);
    lv_obj_set_style_border_width(osd, 2, 0);

    label_raw(osd, title, pad, pad, w - pad * 2 - 8, title_h);
    g_osd_pct = label_raw(osd, "", pad, pad, w - pad * 2 - 8, title_h);
    lv_obj_set_style_text_align(g_osd_pct, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_color(g_osd_pct, g_theme.muted, 0);

    int bar_y = pad + title_h + gap;
    int bar_w = w - pad * 2 - 8;
    box_raw(osd, pad, bar_y, bar_w, bar_h, false);
    g_osd_track_w = bar_w - 2;
    g_osd_bar_h = bar_h - 2;
    g_osd_fill = box_raw(osd, pad + 1, bar_y + 1, 1, g_osd_bar_h, false);
    lv_obj_set_style_bg_color(g_osd_fill, g_theme.accent, 0);
    lv_obj_set_style_border_width(g_osd_fill, 0, 0);

    lv_obj_move_foreground(osd);
    g_osd = osd;

    int fill = g_osd_track_w * pct / 100;
    if(fill < 1) fill = 1;
    lv_obj_set_width(g_osd_fill, fill);
    lv_label_set_text(g_osd_pct, (std::to_string(pct) + "%").c_str());
    g_osd_until = lv_tick_get() + kOsdMs;
}

static void backlight_osd_step(int dir) {
    int idx = backlight_level_index() + (dir > 0 ? 1 : -1);
    backlight_osd_apply(idx);
    draw_osd("背光", backlight_display_percent());
}

// Ctrl+◯/⬠ 走这条。音量本身在 linux_input.cpp 里就已经调完了(见 linux_volume.h),
// 这里只负责把落定的值显示出来 —— 读不到(控件不在)就别亮一个假的 0%。
static void volume_osd_show() {
    const int pct = volume_percent_get();
    if(pct >= 0) draw_osd("音量", pct);
}

// ===========================================================================
// 对外接口
// ===========================================================================

void launcher_ui_create(const std::string &preselect) {
    // 启动器独有的两个设置在这里读一次就常驻内存,改设置的时候才写回盘上。
    g_ui_font_file = launcher_state_read("ui_font_file");
    g_icon_style = launcher_state_read("icon_style");
    if(g_icon_style != "compact") g_icon_style = "grid";   // 认不出、没设过都是网格

    apply_theme_values();
    g_root = lv_screen_active();
    lv_obj_remove_style_all(g_root);
    lv_obj_remove_flag(g_root, LV_OBJ_FLAG_SCROLLABLE);
    load_fonts();
    apply_style();

    g_apps = apps_scan();
    apply_app_order(g_apps);
    g_sel = 0;
    if(!preselect.empty()) {
        for(size_t i = 0; i < g_apps.size(); ++i) {
            if(g_apps[i].name == preselect) { g_sel = (int)i; break; }
        }
    }
    g_error.clear();
    g_launch_request.clear();
    g_screen = Screen::Grid;

    // 手势只挂在根上这一处:瓷砖是它的孩子,而 LVGL 默认给孩子挂了 GESTURE_BUBBLE,
    // 手势会一路冒到根(根是屏幕、没有父对象,冒泡到它为止),所以每一格都覆盖得到。
    lv_obj_add_event_cb(g_root, grid_gesture_cb, LV_EVENT_GESTURE, nullptr);

    render();
}

void launcher_ui_tick() {
    // 背光浮层停手一会儿就自己消失,和显示器上的亮度指示一样
    if(g_osd_until && (int32_t)(lv_tick_get() - g_osd_until) >= 0) osd_hide();

    voice_overlay::tick(launcher_voice_style());

    // 状态栏右侧:时间 / WiFi / 电池。每 5ms 跑一次,只在秒数真的变了才写标签。
    static std::string last_right;
    static uint32_t next_right_ms = 0;
    uint32_t now = lv_tick_get();
    if(next_right_ms == 0 || (int32_t)(now - next_right_ms) >= 0) {
        next_right_ms = now + 5000;
        std::string right = main_status_text();
        if(right != last_right && g_status_right) {
            last_right = right;
            lv_label_set_text(g_status_right, right.c_str());
            fit_status_left();  // 右边变宽变窄(中英切换、电量位数)都要把左边重新收一次
        } else {
            last_right = right;
        }
    }
}

bool launcher_ui_should_quit() {
    // 启动器是开机服务,没有「退出」这回事。真正离开它的唯二方式是 exec 出去、
    // 或者被 runsv 杀掉重启。
    return false;
}

std::string launcher_ui_take_launch_request() {
    std::string req = g_launch_request;
    g_launch_request.clear();
    return req;
}

void launcher_ui_set_error(const std::string &msg) {
    g_error = msg;
    refresh_status_left();
}

// ===========================================================================
// linux_input.cpp 要的那几个符号(它只声明,不依赖任何界面实现)
// ===========================================================================

// 顶排 △ 长按:重扫 ~/Apps。列表是开机扫一次的,图标又是照文件名现认的 —— 新装一个、
// 改个名、或者删掉,不重启启动器就看不出来。这里就地重扫,并把光标留回原来那个 app
// 上(它被删了、或者刚才停在「设置」上,就各自退到一个还有效的位置)。
static void refresh_apps() {
    g_move_mode = false;   // 重扫会把下标全打乱,手里那格的位置就没意义了
    const bool on_settings = (g_sel == settings_tile_idx());
    const std::string was = (!on_settings && g_sel >= 0 && g_sel < (int)g_apps.size())
                                ? g_apps[g_sel].name
                                : std::string();
    g_apps = apps_scan();
    apply_app_order(g_apps);
    g_sel = 0;
    if(on_settings) {
        g_sel = settings_tile_idx();
    } else {
        for(size_t i = 0; i < g_apps.size(); ++i)
            if(g_apps[i].name == was) { g_sel = (int)i; break; }
    }
    g_error.clear();
    render();
}

extern "C" void app_ui_handle_key(int key) {
    // 电源菜单是模态的,吃掉所有按键(第二级确认里 Esc 是返回菜单,不是关掉)
    if(g_power_stage) { power_menu_key(key); return; }
    if(key == KEY_POWER) { power_menu_begin(); return; }
    // 顶排 ◯/⬠:调背光,顺便亮一下浮层
    if(key == KEY_BACKLIGHT_UP || key == KEY_BACKLIGHT_DOWN) {
        backlight_osd_step(key == KEY_BACKLIGHT_UP ? 1 : -1);
        return;
    }
    // Ctrl+◯/⬠:全局音量。音量已经在 linux_input.cpp 那一路调完了(改的是 UAC 的
    // Feature Unit,和界面无关,所以在启动器里按也一样),这儿只亮浮层。
    if(key == KEY_VOLUME_UP || key == KEY_VOLUME_DOWN) {
        volume_osd_show();
        return;
    }
    // 浮层是非模态的,只是贴在根上的一块提示:Esc 只收浮层,其余按键先把浮层
    // 收掉再照常下发,否则下面某次重绘会把它盖住,只剩个半截框。
    if(g_osd_until) {
        if(key == 27) { osd_hide(); return; }
        osd_hide();
    }
    // 小智浮层贴在屏幕最上面,返回键先收它。会话在 daemon 那边照跑(录音、回话都不
    // 受影响),只是不显示了 —— 模块内部会压着不再画回来,直到会话结束或下一轮开始。
    if(voice_overlay::handle_key(key)) return;

    // 顶排 △ 长按:重扫 ~/Apps。哪个界面都能按 —— 它动的是网格的数据,不是当前这一页
    if(key == KEY_REFRESH) { refresh_apps(); return; }

    // 选项浮层是模态的,吃掉所有按键
    if(g_pick_open) { pick_key(key); return; }
    if(g_screen == Screen::Wifi) { wifi_key(key); return; }
    if(g_screen == Screen::Xiaozhi) { xiaozhi_key(key); return; }
    if(g_screen == Screen::Settings) { settings_key(key); return; }

    // 「移动中」:回车把手里那格放下落盘,顶部 ✕ 短按补发的 Esc 放回原处。方向键照旧走
    // 下面的 move_sel(它知道这会儿不能挪到设置那格上)。
    if(g_move_mode) {
        if(key == 27) { move_cancel(); return; }
        if(key == '\n' || key == '\r') { move_commit(); return; }
    }

    if(key == KEY_LEFT || key == 'h') { move_sel(-1); return; }
    if(key == KEY_RIGHT || key == 'l') { move_sel(1); return; }
    // 上下跳一行 = 跳当前风格的列数(网格 4 格,紧凑 6 格)
    if(key == KEY_UP || key == 'k') { move_sel(-grid_cols()); return; }
    if(key == KEY_DOWN || key == 'j') { move_sel(grid_cols()); return; }
    // 顶部 ✕ 短按补发的 Esc:菜单里没有上一级,收掉浮层就到此为止
    if(key == 27) return;
    // 顶部 △ 短按的「回到启动器」:已经在启动器里了,无事可做
    if(key == KEY_BACK_TO_LAUNCHER) return;
    if(key == '\n' || key == '\r') { activate(g_sel); return; }
}

extern "C" void app_ui_request_quit() {
    // Ctrl+Q:启动器是常驻的开机服务,退不出去(见 app_ui_is_main_screen 恒 false)
}

extern "C" bool app_ui_is_main_screen() {
    // 恒 false → linux_input.cpp 里那条 Ctrl+Q 退出的分支永远不成立
    return false;
}

extern "C" bool app_ui_voice_hold_begin() {
    return false;   // 启动器不做语音听写
}

extern "C" void app_ui_voice_hold_end() {
}
