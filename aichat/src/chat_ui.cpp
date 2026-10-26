// AI 聊天的界面层。
//
// 主题表、状态栏右侧(时间/WiFi/电池)、以及输入法的用法和 Launcher / pjournal /
// flomo 是同一份:pjournal 那边也有一套,主题读的是共享设置
// (~/.pjournal-lvgl/settings/theme),一改要一起变,所以只能抄。
//
// 消息区不用 LVGL 的布局:每条消息一个 MdBlock,建完自己量宽高、自己摆位,
// 流式回复时只重画最后那一条。整屏重建只在切视图(开设置/回聊天)时发生。
#include "chat_ui.h"

#include "backlight.h"
#include "chat_http.h"
#include "chat_store.h"
#include "typix_ime.h"
#include "font_manager.h"
#include "key_codes.h"
#include "md_render.h"
#include "providers.h"
#include "settings.h"
#include "typix_voice.h"
#include "voice_hold.h"
#include "voice_overlay.h"
#include "wifi_manager.h"
#include "xiaozhi.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <mutex>
#include <net/if.h>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

// ===========================================================================
// 主题:和 Launcher / pjournal / flomo 是同一张表
// ===========================================================================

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

// AI 气泡几乎贴着底色(只求把「这一段是一块」看出来了),用户气泡重一些 ——
// 左右对齐已经能区分,底色只要一眼扫过去顺就行。
// lv_color_mix 的 mix 是**第一个**参数的权重(255=全是 c1),所以 fg 在前、bg 在后:
// 这样 mix 才是「掺进底色的前景比例」,反了的话暗色主题下气泡会变成浅底浅字。
static lv_color_t bubble_bg(const std::string &role) {
    int mix = role == "user" ? 56 : 20;
    return lv_color_mix(g_theme.fg, g_theme.bg, (uint8_t)mix);
}

static void apply_theme_values() {
    const ThemeDef &t = *theme_def(g_settings.theme());
    g_theme = {lv_color_hex(t.bg), lv_color_hex(t.fg), lv_color_hex(t.muted),
               lv_color_hex(t.accent), lv_color_hex(t.heading)};
}

// ===========================================================================
// 界面尺寸 / 控件原语
// ===========================================================================
// 主题和字号都继承启动器:主题和界面字号在共享设置里,界面字体在
// ~/.typix-launcher/ui_font_file。基准字号取 27(和 Launcher 同一个数),
// 字号一改,写死的像素一律过 ui_px() 换算。

static constexpr int k_ui_ref_font = 27;

static lv_font_t *g_ui_font = nullptr;
static lv_font_t *g_bold_font = nullptr;

static int ui_font_size() { return g_settings.ui_font_size(); }

static int ui_px(int v) {
    if(v == 0 || v == LV_SIZE_CONTENT) return v;
    int n = v * ui_font_size();
    return v > 0 ? (n + k_ui_ref_font / 2) / k_ui_ref_font
                 : (n - k_ui_ref_font / 2) / k_ui_ref_font;
}

static int ui_line_h() {
    int lh = lv_font_get_line_height(g_ui_font ? g_ui_font : LV_FONT_DEFAULT);
    return lh < 12 ? 12 : lh;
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
    lv_obj_set_style_pad_all(obj, ui_px(4), 0);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    return obj;
}

static lv_obj_t *label_at(lv_obj_t *parent, const std::string &text, int x, int y,
                          int w = LV_SIZE_CONTENT, int h = LV_SIZE_CONTENT) {
    lv_obj_t *obj = lv_label_create(parent);
    lv_label_set_text(obj, text.c_str());
    lv_label_set_long_mode(obj, LV_LABEL_LONG_CLIP);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_style_text_color(obj, g_theme.fg, 0);
    lv_obj_set_style_text_font(obj, g_ui_font ? g_ui_font : LV_FONT_DEFAULT, 0);
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    return obj;
}

static void use_bold(lv_obj_t *lbl) {
    if(g_bold_font) lv_obj_set_style_text_font(lbl, g_bold_font, 0);
}

// ===========================================================================
// 字体:读启动器挑的那支
// ===========================================================================

static std::string launcher_state_read(const char *name) {
    const char *home = getenv("HOME");
    if(!home || !*home) return std::string();
    std::string path = std::string(home) + "/.typix-launcher/" + name;
    FILE *f = fopen(path.c_str(), "rb");
    if(!f) return std::string();
    std::string out;
    char buf[512];
    size_t n;
    while((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
    fclose(f);
    while(!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return out;
}

static std::string ui_font_path() {
    std::string configured = launcher_state_read("ui_font_file");
    if(!configured.empty() && g_fonts.supports_cjk(configured)) return configured;
    const char *home = getenv("HOME");
    if(home && *home) {
        std::string p = std::string(home) + "/.fonts/Go-LavaPropo-NF-R.ttf";
        if(g_fonts.supports_cjk(p)) return p;
    }
    for(const auto &f : g_fonts.fonts())
        if(f.name == "Go-LavaPropo-NF-R.ttf") return f.path;
    return std::string();
}

// 可重复调用。g_fonts.load() 按 (路径,字号,样式) 缓存,参数没变时拿回同一个对象。
static void reload_fonts() {
    std::string path = ui_font_path();
    if(!g_fonts.supports_cjk(path)) path = g_fonts.default_font_path();
    g_ui_font = g_fonts.load(path, ui_font_size());

    g_bold_font = nullptr;
    const char *home = getenv("HOME");
    if(home && *home) {
        std::string bold = std::string(home) + "/.fonts/Go-Lava-NF-B.ttf";
        if(access(bold.c_str(), R_OK) == 0) {
            // load_styled 不碰 current_/current_path_,粗体不该冒充「当前字体」
            g_bold_font = g_fonts.load_styled(bold, ui_font_size(), FontStyle::Bold);
            if(g_bold_font && g_bold_font != g_ui_font) g_bold_font->fallback = g_ui_font;
        }
    }

    lv_style_reset(&g_style);
    lv_style_init(&g_style);
    lv_style_set_bg_color(&g_style, g_theme.bg);
    lv_style_set_bg_opa(&g_style, LV_OPA_COVER);
    lv_style_set_text_color(&g_style, g_theme.fg);
    if(g_ui_font) lv_style_set_text_font(&g_style, g_ui_font);
    if(g_root) {
        lv_obj_remove_style_all(g_root);
        lv_obj_add_style(g_root, &g_style, 0);
    }

    // 正文的粗体/斜体:斜体那支设备上没装(MdFonts.italic 留空 = 退回正体),
    // 粗体没有就靠 md_render 的伪粗体(同一段画两遍、偏移 1px)顶着。
    MdFonts mf;
    mf.regular = g_ui_font;
    mf.bold = g_bold_font;
    mf.italic = nullptr;
    md_set_fonts(mf);
}

// ===========================================================================
// 状态栏右侧:时间 / WiFi / 电池(和 Launcher / pjournal / flomo 完全一致)
// ===========================================================================

static std::string trim_copy(std::string s) {
    while(!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t'))
        s.pop_back();
    size_t start = 0;
    while(start < s.size() && (s[start] == ' ' || s[start] == '\t' || s[start] == '\n' || s[start] == '\r'))
        ++start;
    return start ? s.substr(start) : s;
}

static std::string read_file_str(const std::string &path) {
    FILE *f = fopen(path.c_str(), "rb");
    if(!f) return std::string();
    std::string out;
    char buf[512];
    size_t n;
    while((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
    fclose(f);
    return out;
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
        std::string c = trim_copy(read_file_str(dir + "/capacity"));
        if(c.empty()) continue;
        std::string type = trim_copy(read_file_str(dir + "/type"));
        if(type == "Mains" || type == "USB" || type == "USB_C") continue;
        cap = c;
        status = trim_copy(read_file_str(dir + "/status"));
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
        std::string flags = trim_copy(read_file_str(sys + "/flags"));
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

// ===========================================================================
// 布局常量
// ===========================================================================

static int status_bar_h() {
    int lh = ui_line_h();
    if(lh < 16) lh = 16;
    return lh + ui_px(6);
}
static int status_bar_y() { return screen_h() - ui_px(2) - status_bar_h(); }
static int hdr_h() { return ui_line_h() + ui_px(8); }
static int input_h() { return ui_line_h() * 3 + ui_px(6); }
static int input_y() { return status_bar_y() - ui_px(4) - input_h(); }
static int chat_y() { return hdr_h() + ui_px(2); }
static int chat_h() { return input_y() - ui_px(4) - chat_y(); }
static int chat_w() { return screen_w() - 2 * ui_px(6); }
static int bubble_max_w() { return chat_w() * 78 / 100; }

// ===========================================================================
// 界面状态
// ===========================================================================

enum class View { Chat, Settings, ModelPick, Edit, Xz };

static View g_view = View::Chat;
static bool g_should_quit = false;

static lv_obj_t *g_hdr = nullptr;
static lv_obj_t *g_hdr_left = nullptr;
static lv_obj_t *g_hdr_right = nullptr;
static lv_obj_t *g_send_btn = nullptr;
static lv_obj_t *g_chat = nullptr;
static lv_obj_t *g_ta = nullptr;
static lv_obj_t *g_status = nullptr;
static lv_obj_t *g_status_right = nullptr;
static lv_obj_t *g_settings_box = nullptr;
static lv_obj_t *g_osd = nullptr;
static uint32_t g_osd_until = 0;

static std::vector<ChatMessage> g_hist;

struct Bubble {
    MdBlock *b = nullptr;
};
static std::vector<Bubble> g_bubbles;

static std::string g_hdr_status;   // 顶栏右边那行字(出错/进度提示)
static uint32_t g_hdr_status_until = 0;

// ===========================================================================
// 请求状态
// ===========================================================================
// HTTP 流和消息区之间只通过这一小块交接:后台线程往 acc 里追加增量,UI 线程按节流
// 取快照重画最后一个气泡。这样流式期间不需要任何整屏重建。

struct ReqState {
    std::mutex mu;
    std::string acc;      // 已经收到的助手正文
    std::string err;      // 出错信息(空 = 没出错)
    bool done = false;
    bool cancelled = false;
};
static ReqState g_req;
static std::atomic<bool> g_req_abort{false};
static std::thread g_req_thread;
static bool g_sending = false;
static std::string g_applied;      // 已经画进气泡的那份 acc(避免每帧重排)
static uint32_t g_last_apply = 0;

// 顶栏右边那行字:带超时 = 用完自己消失(提示/错误);不带 = 常驻(设置那类视图的标题)
static void set_header_status(const std::string &s, bool sticky = false) {
    bool changed = (s != g_hdr_status);
    g_hdr_status = s;
    g_hdr_status_until = (s.empty() || sticky) ? 0 : lv_tick_get() + 5000;
    if(g_hdr_right && changed) lv_label_set_text(g_hdr_right, s.c_str());
}

// ===========================================================================
// 消息区
// ===========================================================================

static MdTheme md_theme_for(lv_color_t bubble) {
    MdTheme t;
    t.bubble = bubble;
    t.fg = g_theme.fg;
    t.muted = g_theme.muted;
    t.accent = g_theme.accent;
    t.heading = g_theme.heading;
    // 代码围栏整行的底色是压在气泡上的,要和气泡比而不是和屏幕底比
    t.code_bg = lv_color_mix(g_theme.fg, bubble, 34);
    return t;
}

static MdBlock *make_bubble(const std::string &role, const std::string &text) {
    lv_color_t bb = bubble_bg(role);
    MdBlock *b = md_block_create(g_chat, md_theme_for(bb), bubble_max_w(), ui_px(6));
    if(!b) return nullptr;
    md_block_set_text(b, text);
    return b;
}

// 摆位:用户靠右、助手靠左,纵向依次往下摞。滚不滚到底由调用方说。
static void relayout_chat(bool to_bottom) {
    if(!g_chat) return;
    int y = ui_px(4);
    for(size_t i = 0; i < g_bubbles.size(); ++i) {
        lv_obj_t *o = md_block_obj(g_bubbles[i].b);
        if(!o) continue;
        int w = md_block_width(g_bubbles[i].b);
        int hgt = md_block_height(g_bubbles[i].b);
        bool user = i < g_hist.size() && g_hist[i].role == "user";
        int x = user ? (chat_w() - w + ui_px(6)) : ui_px(6);
        lv_obj_set_pos(o, x, y);
        y += hgt + ui_px(6);
    }
    if(to_bottom) lv_obj_scroll_to_y(g_chat, LV_COORD_MAX, LV_ANIM_OFF);
}

static void clear_bubbles() {
    for(Bubble &b : g_bubbles)
        if(b.b) md_block_destroy(b.b);
    g_bubbles.clear();
}

// 用当前 g_hist 重建整条消息区。最后一次请求还在飞的时候,最后那条用 acc 的快照。
static void rebuild_bubbles() {
    clear_bubbles();
    std::string live;
    if(g_sending) {
        std::lock_guard<std::mutex> lk(g_req.mu);
        live = g_req.acc;
    }
    for(size_t i = 0; i < g_hist.size(); ++i) {
        std::string text = g_hist[i].content;
        if(g_sending && i + 1 == g_hist.size()) text = live;
        MdBlock *b = make_bubble(g_hist[i].role, text);
        if(b) g_bubbles.push_back({b});
    }
    relayout_chat(true);
}

// ===========================================================================
// 输入框 / 顶栏 / 状态栏
// ===========================================================================

static void style_textarea(lv_obj_t *ta) {
    lv_obj_set_style_bg_color(ta, g_theme.bg, 0);
    lv_obj_set_style_bg_opa(ta, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(ta, g_theme.fg, 0);
    lv_obj_set_style_text_font(ta, g_ui_font ? g_ui_font : LV_FONT_DEFAULT, 0);
    lv_obj_set_style_border_color(ta, g_theme.muted, 0);
    lv_obj_set_style_border_width(ta, 2, 0);
    lv_obj_set_style_radius(ta, 0, 0);
    lv_obj_set_style_outline_width(ta, 0, 0);
    lv_obj_set_style_pad_all(ta, ui_px(4), 0);
    lv_obj_set_style_bg_color(ta, g_theme.accent, LV_PART_CURSOR);
    lv_obj_set_style_bg_opa(ta, LV_OPA_COVER, LV_PART_CURSOR);
    lv_obj_set_style_text_font(ta, g_ui_font ? g_ui_font : LV_FONT_DEFAULT, LV_PART_TEXTAREA_PLACEHOLDER);
    lv_obj_set_style_text_color(ta, g_theme.muted, LV_PART_TEXTAREA_PLACEHOLDER);
}

static void draw_header() {
    g_hdr = lv_obj_create(g_root);
    lv_obj_set_pos(g_hdr, 0, 0);
    lv_obj_set_size(g_hdr, screen_w(), hdr_h());
    lv_obj_set_style_radius(g_hdr, 0, 0);
    lv_obj_set_style_border_width(g_hdr, 0, 0);
    lv_obj_set_style_pad_all(g_hdr, 0, 0);
    lv_obj_set_style_bg_opa(g_hdr, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(g_hdr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *rule = lv_obj_create(g_hdr);
    lv_obj_set_pos(rule, ui_px(6), hdr_h() - 2);
    lv_obj_set_size(rule, screen_w() - 2 * ui_px(6), 1);
    lv_obj_set_style_radius(rule, 0, 0);
    lv_obj_set_style_border_width(rule, 0, 0);
    lv_obj_set_style_pad_all(rule, 0, 0);
    lv_obj_set_style_bg_color(rule, g_theme.muted, 0);
    lv_obj_set_style_bg_opa(rule, LV_OPA_COVER, 0);
    lv_obj_remove_flag(rule, LV_OBJ_FLAG_SCROLLABLE);

    std::string title = std::string("AI聊天 · ") + current_model()->label;
    g_hdr_left = label_at(g_hdr, title, ui_px(6), ui_px(4), screen_w() / 2, ui_line_h());
    use_bold(g_hdr_left);

    g_hdr_right = label_at(g_hdr, g_hdr_status, screen_w() / 2, ui_px(4), screen_w() / 2 - ui_px(12),
                           ui_line_h());
    lv_obj_set_style_text_align(g_hdr_right, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_color(g_hdr_right, g_theme.muted, 0);
    lv_obj_set_style_text_font(g_hdr_right, g_ui_font ? g_ui_font : LV_FONT_DEFAULT, 0);
    lv_obj_set_pos(g_hdr_right, screen_w() / 2 + ui_px(6), ui_px(4));
    lv_obj_set_size(g_hdr_right, screen_w() / 2 - ui_px(12), ui_line_h());
    lv_label_set_long_mode(g_hdr_right, LV_LABEL_LONG_DOT);
}

static void draw_chat_area() {
    g_chat = lv_obj_create(g_root);
    lv_obj_set_pos(g_chat, ui_px(0), chat_y());
    lv_obj_set_size(g_chat, screen_w(), chat_h());
    lv_obj_set_style_radius(g_chat, 0, 0);
    lv_obj_set_style_border_width(g_chat, 0, 0);
    lv_obj_set_style_pad_all(g_chat, 0, 0);
    lv_obj_set_style_bg_opa(g_chat, LV_OPA_TRANSP, 0);
    lv_obj_set_scroll_dir(g_chat, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(g_chat, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_style_width(g_chat, 3, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_color(g_chat, g_theme.muted, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(g_chat, LV_OPA_50, LV_PART_SCROLLBAR);
}

static void draw_input_area() {
    int y = input_y();
    int send_w = ui_px(56);
    int ta_w = screen_w() - 2 * ui_px(6) - send_w - ui_px(4);

    g_ta = lv_textarea_create(g_root);
    lv_obj_set_pos(g_ta, ui_px(6), y);
    lv_obj_set_size(g_ta, ta_w, input_h());
    style_textarea(g_ta);
    lv_textarea_set_placeholder_text(g_ta, "说点什么…(Ctrl+Enter 发送)");
    lv_textarea_set_text(g_ta, "");

    g_send_btn = box_raw(g_root, ui_px(6) + ta_w + ui_px(4), y, send_w, input_h(), true);
    lv_obj_t *lbl = lv_label_create(g_send_btn);
    lv_label_set_text(lbl, "发送");
    lv_obj_set_style_text_font(lbl, g_ui_font ? g_ui_font : LV_FONT_DEFAULT, 0);
    lv_obj_set_style_text_color(lbl, g_theme.bg, 0);
    lv_obj_center(lbl);
    static int send_tag = 1;
    lv_obj_set_user_data(g_send_btn, &send_tag);
}

static void draw_status_bar() {
    int y = status_bar_y();
    int h = status_bar_h();
    const lv_font_t *f = g_ui_font ? g_ui_font : LV_FONT_DEFAULT;

    lv_obj_t *rule = lv_obj_create(g_root);
    lv_obj_set_pos(rule, ui_px(6), y);
    lv_obj_set_size(rule, screen_w() - 2 * ui_px(6), 1);
    lv_obj_set_style_radius(rule, 0, 0);
    lv_obj_set_style_border_width(rule, 0, 0);
    lv_obj_set_style_pad_all(rule, 0, 0);
    lv_obj_set_style_bg_color(rule, g_theme.muted, 0);
    lv_obj_set_style_bg_opa(rule, LV_OPA_COVER, 0);
    lv_obj_remove_flag(rule, LV_OBJ_FLAG_SCROLLABLE);

    std::string right = clock_label() + " " + wifi_status_label() + " " +
                        battery_percent_label();
    g_status_right = label_at(g_root, right, ui_px(6), y, screen_w() - 2 * ui_px(6), h);
    lv_obj_set_style_text_align(g_status_right, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_color(g_status_right, g_theme.muted, 0);
    lv_obj_set_style_pad_top(g_status_right, ui_px(2), 0);

    int right_w = f ? (int)lv_text_get_width(right.c_str(), (uint32_t)right.size(), f, 0) : 0;
    int left_w = screen_w() - 2 * ui_px(6) - right_w - ui_px(16);
    if(left_w < ui_px(120)) left_w = ui_px(120);

    std::string left = "长按 ✕ 设置 · △ 退出";
    if(typix_ime().active() && !typix_ime().schema_name().empty())
        left = typix_ime().schema_name() + " · 长按✕设置";

    g_status = label_at(g_root, left, ui_px(6), y, left_w, h);
    lv_obj_set_style_text_color(g_status, g_theme.muted, 0);
    lv_obj_set_style_pad_top(g_status, ui_px(2), 0);
    lv_label_set_long_mode(g_status, LV_LABEL_LONG_DOT);
}

// ===========================================================================
// 候选条(横排:上行编码、分隔线、下行候选),从 flomo/pjournal 逐字搬来
// ===========================================================================

static lv_obj_t *g_ime_bar = nullptr;
static lv_obj_t *g_ime_head = nullptr;
static lv_obj_t *g_ime_cands = nullptr;
static lv_obj_t *g_ime_rule = nullptr;

static const lv_font_t *ime_font() { return g_ui_font ? g_ui_font : LV_FONT_DEFAULT; }

static int ime_line_h() {
    int lh = lv_font_get_line_height(ime_font());
    return lh < 12 ? 12 : lh;
}

static int ime_bar_h() {
    return ui_px(4) * 2 + ime_line_h() + ui_px(2) * 2 + 1 + ime_line_h();
}

static void create_ime_bar() {
    if(g_ime_bar) return;
    g_ime_bar = box_raw(g_root, ui_px(6), 0, ui_px(120), ime_bar_h(), false);
    lv_obj_set_style_pad_all(g_ime_bar, ui_px(4), 0);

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

static void update_ime_bar() {
    if(g_view != View::Chat && g_view != View::Edit) {
        if(g_ime_bar) lv_obj_add_flag(g_ime_bar, LV_OBJ_FLAG_HIDDEN);
        return;
    }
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

    const lv_font_t *f = ime_font();
    int head_w = f ? (int)lv_text_get_width(head.c_str(), (uint32_t)head.size(), f, 0) : 0;
    int cand_w = f ? (int)lv_text_get_width(s.c_str(), (uint32_t)s.size(), f, 0) : 0;
    int box_w = (head_w > cand_w ? head_w : cand_w) + ui_px(4) * 2 + 2;
    if(box_w < ui_px(120)) box_w = ui_px(120);
    int max_w = screen_w() - 2 * ui_px(6);
    if(box_w > max_w) box_w = max_w;

    // 候选条固定摆在输入框正上方:输入框就在屏幕下沿,没法再往下让
    int y = input_y() - ime_bar_h() - ui_px(2);
    if(y < chat_y()) y = chat_y();

    lv_label_set_text(g_ime_head, head.c_str());
    lv_label_set_text(g_ime_cands, s.c_str());
    int lh = ime_line_h();
    lv_obj_set_pos(g_ime_head, 0, 0);
    lv_obj_set_size(g_ime_head, box_w - ui_px(4) * 2 - 2, lh);
    lv_obj_set_pos(g_ime_rule, 0, lh + ui_px(2));
    lv_obj_set_size(g_ime_rule, box_w - ui_px(4) * 2 - 2, 1);
    lv_obj_set_pos(g_ime_cands, 0, lh + ui_px(2) + 1 + ui_px(2));
    lv_obj_set_size(g_ime_cands, box_w - ui_px(4) * 2 - 2, lh);

    lv_obj_set_pos(g_ime_bar, ui_px(6), y);
    lv_obj_set_size(g_ime_bar, box_w, ime_bar_h());
    lv_obj_move_foreground(g_ime_bar);
}

// ===========================================================================
// 背光浮层
// ===========================================================================

static void draw_backlight_osd() {
    if(g_osd) {
        lv_obj_delete(g_osd);
        g_osd = nullptr;
    }
    int pct = backlight_current_percent();
    if(pct <= 0) return;
    char buf[32];
    snprintf(buf, sizeof(buf), "亮度 %d%%", pct);
    int w = ui_px(120), h = ui_line_h() + ui_px(10);
    g_osd = box_raw(g_root, (screen_w() - w) / 2, (screen_h() - h) / 2, w, h, true);
    lv_obj_t *l = lv_label_create(g_osd);
    lv_label_set_text(l, buf);
    lv_obj_set_style_text_font(l, g_ui_font ? g_ui_font : LV_FONT_DEFAULT, 0);
    lv_obj_set_style_text_color(l, g_theme.bg, 0);
    lv_obj_center(l);
    g_osd_until = lv_tick_get() + 1500;
}

static void backlight_osd_step(int dir) {
    int pct = backlight_current_percent();
    if(pct <= 0) pct = 40;
    pct += dir > 0 ? 10 : -10;
    if(pct < 5) pct = 5;
    if(pct > 100) pct = 100;
    backlight_set_percent(pct);
    draw_backlight_osd();
}

static void backlight_osd_hide() {
    g_osd_until = 0;
    if(g_osd) {
        lv_obj_delete(g_osd);
        g_osd = nullptr;
    }
}

// ===========================================================================
// 设置页
// ===========================================================================

enum class RowAct { Model, ApiKey, SysPrompt, Baidu, Xiaozhi, Clear };

struct SettingRow {
    RowAct act;
    std::string label;
    std::string value;
};

static std::vector<SettingRow> g_rows;
static int g_row_sel = 0;
static std::string g_toast;

static std::string preview(const std::string &s, size_t n = 14) {
    if(s.empty()) return "(空)";
    std::string flat;
    for(char c : s) flat += (c == '\n' || c == '\r') ? ' ' : c;
    // 按字符截断,别把 UTF-8 序列劈开
    size_t chars = 0, i = 0;
    while(i < flat.size() && chars < n) {
        unsigned char c = (unsigned char)flat[i];
        i += (c < 0x80) ? 1 : (c < 0xE0) ? 2 : (c < 0xF0) ? 3 : 4;
        ++chars;
    }
    if(i < flat.size()) return flat.substr(0, i) + "…";
    return flat;
}

static void build_rows() {
    const ModelDef *m = current_model();
    g_rows.clear();
    g_rows.push_back({RowAct::Model, "模型", m->label});

    if(m->kind != ProviderKind::Xiaozhi) {
        bool has = !model_api_key(*m).empty();
        g_rows.push_back({RowAct::ApiKey, "API Key", has ? "已设置" : "未设置"});
    }
    g_rows.push_back({RowAct::SysPrompt, "系统提示词", preview(chat_system_prompt())});

    bool has_baidu = !g_settings.get("baidu_asr_api_key", "").empty() &&
                     !g_settings.get("baidu_asr_secret_key", "").empty();
    g_rows.push_back({RowAct::Baidu, "语音识别 Key", has_baidu ? "已设置" : "未设置"});

    g_rows.push_back({RowAct::Xiaozhi, "小智", xz_status().empty() ? "未连接" : xz_status()});

    g_rows.push_back({RowAct::Clear, "清空对话",
                      g_hist.empty() ? "(无消息)" : std::to_string(g_hist.size()) + " 条"});

    if(g_row_sel >= (int)g_rows.size()) g_row_sel = (int)g_rows.size() - 1;
    if(g_row_sel < 0) g_row_sel = 0;
}

static void draw_settings() {
    build_rows();

    int y = hdr_h() + ui_px(4);
    int row_h = ui_line_h() + ui_px(10);
    int x = ui_px(10);
    int w = screen_w() - 2 * ui_px(10);

    lv_obj_t *box = lv_obj_create(g_root);
    lv_obj_set_pos(box, 0, y);
    lv_obj_set_size(box, screen_w(), status_bar_y() - ui_px(4) - y);
    lv_obj_set_style_radius(box, 0, 0);
    lv_obj_set_style_border_width(box, 0, 0);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_TRANSP, 0);
    lv_obj_set_scroll_dir(box, LV_DIR_VER);
    g_settings_box = box;

    static int row_tags[64];
    for(size_t i = 0; i < g_rows.size(); ++i) {
        int ry = (int)i * (row_h + ui_px(4));
        lv_obj_t *row = box_raw(box, x, ry, w, row_h, (int)i == g_row_sel);
        lv_obj_set_style_border_color(row, g_theme.muted, 0);
        if((int)i == g_row_sel) lv_obj_set_style_border_color(row, g_theme.fg, 0);
        row_tags[i] = (int)i;
        lv_obj_set_user_data(row, &row_tags[i]);

        lv_obj_t *lbl = lv_label_create(row);
        lv_label_set_text(lbl, g_rows[i].label.c_str());
        lv_obj_set_style_text_font(lbl, g_ui_font ? g_ui_font : LV_FONT_DEFAULT, 0);
        lv_obj_set_style_text_color(lbl, (int)i == g_row_sel ? g_theme.bg : g_theme.fg, 0);
        lv_obj_set_pos(lbl, ui_px(4), ui_px(4));

        lv_obj_t *val = lv_label_create(row);
        lv_label_set_text(val, g_rows[i].value.c_str());
        lv_obj_set_style_text_font(val, g_ui_font ? g_ui_font : LV_FONT_DEFAULT, 0);
        lv_obj_set_style_text_color(val, (int)i == g_row_sel ? g_theme.bg : g_theme.muted, 0);
        lv_label_set_long_mode(val, LV_LABEL_LONG_DOT);
        lv_obj_set_size(val, w - ui_px(4) * 2, row_h - ui_px(4) * 2);
        lv_obj_set_style_text_align(val, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_pos(val, ui_px(4), ui_px(4));
        lv_obj_move_foreground(val);
    }

    // 让选中的那行始终在可视区里
    int sel_y = g_row_sel * (row_h + ui_px(4));
    int view_h = status_bar_y() - ui_px(4) - y;
    if(sel_y + row_h > view_h) lv_obj_scroll_to_y(box, sel_y + row_h - view_h + ui_px(4), LV_ANIM_OFF);
    if(sel_y < (int)lv_obj_get_scroll_y(box)) lv_obj_scroll_to_y(box, sel_y, LV_ANIM_OFF);
}

// ---- 模型选择 ----

static void draw_model_pick() {
    const auto &ms = models();
    int y = hdr_h() + ui_px(4) + ui_px(4);
    int row_h = ui_line_h() + ui_px(12);
    int x = ui_px(10);
    int w = screen_w() - 2 * ui_px(10);
    int view_h = status_bar_y() - ui_px(4) - y;

    lv_obj_t *box = lv_obj_create(g_root);
    lv_obj_set_pos(box, 0, y);
    lv_obj_set_size(box, screen_w(), view_h);
    lv_obj_set_style_radius(box, 0, 0);
    lv_obj_set_style_border_width(box, 0, 0);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_TRANSP, 0);
    lv_obj_set_scroll_dir(box, LV_DIR_VER);

    std::string cur = current_model()->id;
    static int model_tags[64];
    for(size_t i = 0; i < ms.size(); ++i) {
        int ry = (int)i * (row_h + ui_px(4));
        lv_obj_t *row = box_raw(box, x, ry, w, row_h, (int)i == g_row_sel);
        lv_obj_set_style_border_color(row, g_theme.muted, 0);
        if((int)i == g_row_sel) lv_obj_set_style_border_color(row, g_theme.fg, 0);
        model_tags[i] = (int)i;
        lv_obj_set_user_data(row, &model_tags[i]);

        lv_obj_t *lbl = lv_label_create(row);
        lv_label_set_text(lbl, ms[i].label);
        lv_obj_set_style_text_font(lbl, g_ui_font ? g_ui_font : LV_FONT_DEFAULT, 0);
        lv_obj_set_style_text_color(lbl, (int)i == g_row_sel ? g_theme.bg : g_theme.fg, 0);
        lv_obj_set_pos(lbl, ui_px(4), ui_px(4));

        lv_obj_t *desc = lv_label_create(row);
        lv_label_set_text(desc, ms[i].desc);
        lv_obj_set_style_text_font(desc, g_ui_font ? g_ui_font : LV_FONT_DEFAULT, 0);
        lv_obj_set_style_text_color(desc, (int)i == g_row_sel ? g_theme.bg : g_theme.muted, 0);
        lv_label_set_long_mode(desc, LV_LABEL_LONG_DOT);
        lv_obj_set_size(desc, w - ui_px(4) * 2, row_h - ui_px(4) * 2);
        lv_obj_set_style_text_align(desc, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_pos(desc, ui_px(4), ui_px(4));
        lv_obj_move_foreground(desc);
    }
    (void)cur;
}

// ---- 文本编辑 ----

static std::string g_edit_label;
static std::string g_edit_key;      // 进编辑页时填进去的旧值
static bool g_edit_is_prompt = false;

static void draw_edit() {
    int y = hdr_h() + ui_px(6);
    g_ta = lv_textarea_create(g_root);
    lv_obj_set_pos(g_ta, ui_px(10), y);
    lv_obj_set_size(g_ta, screen_w() - 2 * ui_px(10), status_bar_y() - ui_px(4) - y);
    style_textarea(g_ta);
    lv_textarea_set_text(g_ta, g_edit_key.c_str());
    lv_obj_add_state(g_ta, LV_STATE_FOCUSED);
}

// ---- 小智 ----

static std::string g_xz_info;

static void draw_xz() {
    int y = hdr_h() + ui_px(6);
    int w = screen_w() - 2 * ui_px(10);
    lv_obj_t *box = box_raw(g_root, ui_px(10), y, w, status_bar_y() - ui_px(4) - y, false);
    lv_obj_set_style_border_color(box, g_theme.muted, 0);
    lv_obj_t *lbl = lv_label_create(box);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_size(lbl, w - ui_px(12), status_bar_y() - ui_px(4) - y - ui_px(12));
    lv_obj_set_style_text_font(lbl, g_ui_font ? g_ui_font : LV_FONT_DEFAULT, 0);
    lv_obj_set_style_text_color(lbl, g_theme.fg, 0);
    lv_label_set_text(lbl, g_xz_info.c_str());
}

// ===========================================================================
// 整屏重建
// ===========================================================================

static void render() {
    if(!g_root) return;
    lv_obj_clean(g_root);
    g_hdr = g_hdr_left = g_hdr_right = g_send_btn = g_chat = g_ta = nullptr;
    g_status = g_status_right = g_ime_bar = g_ime_head = g_ime_cands = g_ime_rule = nullptr;
    g_settings_box = nullptr;
    g_osd = nullptr;
    // 气泡对象挂在 g_chat 底下,上面那句 lv_obj_clean 已经把整棵树连它们一起删了。
    // 这里只能丢指针,不能再走 clear_bubbles():那会对已释放的 lv_obj 再 delete 一次,
    // 用已释放对象的事件链表跳到野地址(长按 ✕ 进设置就是这么崩的)。
    g_bubbles.clear();

    // 顶栏右边那行字各视图自己定。回聊天就把开设置时留下的那句清掉 ——
    // 提示/错误是临时状态,由 set_header_status 在会话过程中另行覆盖。
    switch(g_view) {
    case View::Chat:
        g_hdr_status.clear();
        g_hdr_status_until = 0;
        break;
    case View::Settings: set_header_status("设置", true); break;
    case View::ModelPick: set_header_status("选择模型", true); break;
    case View::Edit:
        set_header_status(g_edit_label + " · Ctrl+Enter 保存 · Esc 取消", true);
        break;
    case View::Xz: set_header_status("小智 · Enter 激活/重连 · Esc 返回", true); break;
    }

    draw_header();
    if(g_view == View::Chat) {
        draw_chat_area();
        rebuild_bubbles();
        draw_input_area();
    } else if(g_view == View::Settings) {
        draw_settings();
    } else if(g_view == View::ModelPick) {
        draw_model_pick();
    } else if(g_view == View::Edit) {
        draw_edit();
    } else if(g_view == View::Xz) {
        draw_xz();
    }
    draw_status_bar();
    update_ime_bar();
}

// ===========================================================================
// 请求:HTTP 流 / 小智
// ===========================================================================

// 一把梭:把某条助手消息定稿(写进 g_hist、落盘)。出错且一个字都没有时,
// 把那个空气泡和占位的助手消息一起撤掉,免得往会话里塞一条空的。
static void finalize_request(const std::string &err) {
    std::string full;
    {
        std::lock_guard<std::mutex> lk(g_req.mu);
        full = g_req.acc;
    }
    g_sending = false;
    g_applied.clear();
    if(g_req_thread.joinable()) g_req_thread.join();

    if(!g_hist.empty() && g_hist.back().role == "assistant") {
        if(full.empty()) {
            g_hist.pop_back();
            if(!g_bubbles.empty()) {
                md_block_destroy(g_bubbles.back().b);
                g_bubbles.pop_back();
            }
        } else {
            g_hist.back().content = full;
            if(!g_bubbles.empty()) {
                md_block_set_text(g_bubbles.back().b, full);
                relayout_chat(true);
            }
        }
    }
    chat_session_save(g_hist);

    if(!err.empty()) set_header_status(err);
    else set_header_status("");
}

static void pump_http() {
    std::string acc;
    bool done = false, cancelled = false;
    std::string err;
    {
        std::lock_guard<std::mutex> lk(g_req.mu);
        acc = g_req.acc;
        done = g_req.done;
        cancelled = g_req.cancelled;
        err = g_req.err;
    }

    uint32_t now = lv_tick_get();
    bool due = done || g_applied.empty() || (int32_t)(now - g_last_apply) >= 80;
    if(due && acc != g_applied) {
        g_applied = acc;
        g_last_apply = now;
        if(!g_bubbles.empty()) {
            md_block_set_text(g_bubbles.back().b, acc);
            relayout_chat(true);
        }
    }
    if(!done) return;
    if(cancelled) finalize_request("已停止");
    else finalize_request(err);
}

static void pump_xiaozhi() {
    XzEvent ev;
    bool got = false;
    while(xz_poll(ev)) {
        got = true;
        if(ev.kind == XzEventKind::Delta) {
            std::lock_guard<std::mutex> lk(g_req.mu);
            g_req.acc += ev.text;
        } else if(ev.kind == XzEventKind::Done) {
            std::lock_guard<std::mutex> lk(g_req.mu);
            g_req.done = true;
        } else if(ev.kind == XzEventKind::Error) {
            std::lock_guard<std::mutex> lk(g_req.mu);
            g_req.err = ev.text;
            g_req.done = true;
        } else if(ev.kind == XzEventKind::Status) {
            set_header_status(ev.text);
        }
    }
    if(!got && !g_sending) return;

    // 小智那条链路没有「请求线程」,done 由事件自己带上来
    if(g_sending) {
        std::string acc;
        bool done;
        {
            std::lock_guard<std::mutex> lk(g_req.mu);
            acc = g_req.acc;
            done = g_req.done;
        }
        uint32_t now = lv_tick_get();
        if(done || (int32_t)(now - g_last_apply) >= 80) {
            if(acc != g_applied) {
                g_applied = acc;
                g_last_apply = now;
                if(!g_bubbles.empty()) {
                    md_block_set_text(g_bubbles.back().b, acc);
                    relayout_chat(true);
                }
            }
        }
        if(done) {
            std::string err;
            {
                std::lock_guard<std::mutex> lk(g_req.mu);
                err = g_req.err;
            }
            finalize_request(err);
        }
    }
}

static void begin_request(const ModelDef &m) {
    if(g_req_thread.joinable()) g_req_thread.join();
    {
        std::lock_guard<std::mutex> lk(g_req.mu);
        g_req.acc.clear();
        g_req.err.clear();
        g_req.done = false;
        g_req.cancelled = false;
    }
    g_req_abort = false;
    g_applied.clear();
    g_last_apply = 0;
    g_sending = true;

    if(m.kind == ProviderKind::Xiaozhi) {
        if(!xz_running()) xz_start();
        if(g_hist.size() >= 2) xz_send_text(g_hist[g_hist.size() - 2].content);
        set_header_status("小智正在回复…");
        return;
    }

    std::string url = m.url;
    std::vector<std::string> hdrs = chat_headers(m);
    std::string body = build_chat_body(m, g_hist, true);
    set_header_status("正在回复…");

    g_req_thread = std::thread([url, hdrs, body]() {
        SseCallbacks cb;
        cb.on_delta = [](const std::string &d) {
            std::lock_guard<std::mutex> lk(g_req.mu);
            g_req.acc += d;
        };
        cb.abort = [] { return g_req_abort.load(); };
        SseResult r = http_stream_sse(url, hdrs, body, cb);
        std::lock_guard<std::mutex> lk(g_req.mu);
        g_req.cancelled = r.cancelled;
        if(!r.ok) g_req.err = r.error.empty() ? ("请求失败 " + std::to_string(r.status)) : r.error;
        g_req.done = true;
    });
}

// ===========================================================================
// 发送
// ===========================================================================

static void do_send() {
    if(g_view != View::Chat || g_sending || !g_ta) return;
    std::string text = trim_copy(lv_textarea_get_text(g_ta));
    if(text.empty()) return;

    const ModelDef *m = current_model();
    std::string why;
    if(!model_ready(*m, why)) {
        set_header_status(why);
        return;
    }

    lv_textarea_set_text(g_ta, "");
    typix_ime().set_active(false);
    update_ime_bar();

    g_hist.push_back({"user", text});
    g_hist.push_back({"assistant", ""});
    MdBlock *ub = make_bubble("user", text);
    if(ub) g_bubbles.push_back({ub});
    MdBlock *ab = make_bubble("assistant", "");
    if(ab) g_bubbles.push_back({ab});
    relayout_chat(true);
    chat_session_save(g_hist);

    begin_request(*m);
}

static void do_stop() {
    if(!g_sending) return;
    if(current_model()->kind == ProviderKind::Xiaozhi) xz_abort();
    else g_req_abort = true;
}

// 只管清数据。气泡由调用方那边的 render() 重建 —— 这个动作是在设置页里点的,
// 那时候 g_chat 不存在,这里够不着消息区。
static void do_clear() {
    if(g_sending) do_stop();
    chat_session_clear();
    g_hist.clear();
}

// ===========================================================================
// 按键
// ===========================================================================

// 返回 true 表示这个键被输入法吃掉了(上屏串已经写进 textarea)。
static bool ime_key(int key, lv_obj_t *ta) {
    if(!ta) return false;
    if(key == KEY_IME_TOGGLE) {
        typix_ime().toggle();
        update_ime_bar();
        return true;
    }
    std::string out;
    if(typix_ime().handle_key(key, out)) {
        if(!out.empty()) lv_textarea_add_text(ta, out.c_str());
        update_ime_bar();
        return true;
    }
    return false;
}

static bool plain_text_key(int key, lv_obj_t *ta) {
    if(!ta) return false;
    if(key == KEY_LEFT) { lv_textarea_cursor_left(ta); return true; }
    if(key == KEY_RIGHT) { lv_textarea_cursor_right(ta); return true; }
    if(key == KEY_UP) { lv_textarea_cursor_up(ta); return true; }
    if(key == KEY_DOWN) { lv_textarea_cursor_down(ta); return true; }
    if(key == KEY_HOME) { lv_textarea_set_cursor_pos(ta, 0); return true; }
    if(key == KEY_END) { lv_textarea_set_cursor_pos(ta, LV_TEXTAREA_CURSOR_LAST); return true; }
    if(key == 8) { lv_textarea_delete_char(ta); return true; }
    if(key == 127) { lv_textarea_delete_char_forward(ta); return true; }
    if(key == '\n' || key == '\r') {
        lv_textarea_add_char(ta, '\n');
        return true;
    }
    if(key >= 32 && key < 127) {
        lv_textarea_add_char(ta, (uint32_t)key);
        return true;
    }
    return false;
}

static void chat_key(int key) {
    if(key == KEY_CTRL_ENTER) { do_send(); return; }
    // 正在回复时 Esc 一律是「打断」,不给输入法
    if(key == 27 && g_sending) { do_stop(); return; }
    if(key == KEY_PAGE_UP) {
        lv_obj_scroll_by(g_chat, 0, chat_h() - ui_line_h(), LV_ANIM_OFF);
        return;
    }
    if(key == KEY_PAGE_DOWN) {
        lv_obj_scroll_by(g_chat, 0, -(chat_h() - ui_line_h()), LV_ANIM_OFF);
        return;
    }
    // 输入法优先:组字时上下左右都归它翻页/选字(没组字时 handle_key 返回 false,照样往下走)
    if(ime_key(key, g_ta)) return;
    if(key == KEY_SHIFT_UP) {
        lv_obj_scroll_by(g_chat, 0, ui_line_h(), LV_ANIM_OFF);
        return;
    }
    if(key == KEY_SHIFT_DOWN) {
        lv_obj_scroll_by(g_chat, 0, -ui_line_h(), LV_ANIM_OFF);
        return;
    }
    if(key == 27) {
        if(g_ta) {
            lv_textarea_set_text(g_ta, "");
            typix_ime().set_active(false);
            update_ime_bar();
        }
        return;
    }
    plain_text_key(key, g_ta);
}

static void settings_key(int key) {
    int n = (int)g_rows.size();
    if(key == KEY_UP) { g_row_sel = (g_row_sel + n - 1) % n; render(); return; }
    if(key == KEY_DOWN) { g_row_sel = (g_row_sel + 1) % n; render(); return; }
    if(key == KEY_PAGE_UP) { g_row_sel = 0; render(); return; }
    if(key == KEY_PAGE_DOWN) { g_row_sel = n - 1; render(); return; }
    if(key == 27) { g_view = View::Chat; render(); return; }
    if(key == '\n' || key == '\r' || key == KEY_CTRL_ENTER) {
        if(g_row_sel < 0 || g_row_sel >= n) return;
        switch(g_rows[g_row_sel].act) {
        case RowAct::Model: g_view = View::ModelPick; g_row_sel = 0; render(); break;
        case RowAct::ApiKey: {
            const ModelDef *m = current_model();
            g_edit_label = std::string(m->label) + " API Key";
            g_edit_is_prompt = false;
            g_edit_key = g_settings.get(m->key_setting, "");
            g_view = View::Edit;
            render();
            break;
        }
        case RowAct::SysPrompt:
            g_edit_label = "系统提示词";
            g_edit_is_prompt = true;
            g_edit_key = g_settings.get("ai_system_prompt", "");
            g_view = View::Edit;
            render();
            break;
        case RowAct::Baidu:
            g_edit_label = "百度语音 Key(API Key:Secret Key)";
            g_edit_is_prompt = false;
            g_edit_key = g_settings.get("baidu_asr_api_key", "") + ":" +
                         g_settings.get("baidu_asr_secret_key", "");
            g_view = View::Edit;
            render();
            break;
        case RowAct::Xiaozhi:
            g_view = View::Xz;
            g_xz_info = "正在检查…";
            render();
            lv_refr_now(nullptr);
            {
                XzOta o = xz_ota_check();
                if(!o.ok) {
                    g_xz_info = "检查失败:" + (o.error.empty() ? o.message : o.error);
                } else if(o.bound) {
                    g_xz_info = "已绑定。\n\n" + xz_status() + "\n\nws:" + o.ws_url;
                    xz_reconnect();
                } else {
                    g_xz_info = "还没绑定设备。\n\n激活码:" + o.code +
                                "\n\n去 xiaozhi.me 上添加设备,填这个码;绑好后回车重连。";
                }
                render();
            }
            break;
        case RowAct::Clear: do_clear(); render(); break;
        }
        return;
    }
}

static void model_pick_key(int key) {
    int n = (int)models().size();
    if(key == KEY_UP) { g_row_sel = (g_row_sel + n - 1) % n; render(); return; }
    if(key == KEY_DOWN) { g_row_sel = (g_row_sel + 1) % n; render(); return; }
    if(key == 27) { g_view = View::Settings; render(); return; }
    if(key == '\n' || key == '\r' || key == KEY_CTRL_ENTER) {
        if(g_row_sel < 0 || g_row_sel >= n) return;
        chat_state_set("model", models()[g_row_sel].id);
        g_view = View::Settings;
        render();
        return;
    }
}

// 编辑页保存:两个 Key 字段是一行「a:b」,其余原样存。
static void edit_save() {
    if(!g_ta) return;
    std::string v = trim_copy(lv_textarea_get_text(g_ta));
    if(g_edit_label.rfind("百度", 0) == 0) {
        size_t c = v.find(':');
        if(c == std::string::npos) {
            g_settings.set("baidu_asr_api_key", v);
            g_settings.set("baidu_asr_secret_key", "");
        } else {
            g_settings.set("baidu_asr_api_key", trim_copy(v.substr(0, c)));
            g_settings.set("baidu_asr_secret_key", trim_copy(v.substr(c + 1)));
        }
    } else if(g_edit_is_prompt) {
        g_settings.set("ai_system_prompt", v);
    } else {
        g_settings.set(current_model()->key_setting, v);
    }
    typix_ime().set_active(false);
    g_view = View::Settings;
    g_ta = nullptr;
    render();
}

static void edit_key(int key) {
    if(key == 27) {
        typix_ime().set_active(false);
        g_ta = nullptr;
        g_view = View::Settings;
        render();
        return;
    }
    if(key == KEY_CTRL_ENTER) { edit_save(); return; }
    if(ime_key(key, g_ta)) return;
    if(plain_text_key(key, g_ta)) return;
}

static void xz_key(int key) {
    if(key == 27) { g_view = View::Settings; render(); return; }
    if(key == '\n' || key == '\r' || key == KEY_CTRL_ENTER) {
        g_xz_info = "正在连接…";
        render();
        lv_refr_now(nullptr);
        XzOta o = xz_ota_check();
        if(!o.ok) g_xz_info = "检查失败:" + (o.error.empty() ? o.message : o.error);
        else if(o.bound) { g_xz_info = "已绑定,正在重连…"; xz_reconnect(); }
        else g_xz_info = "激活码:" + o.code + "\n去 xiaozhi.me 添加设备后回车重试。";
        render();
    }
}

// ===========================================================================
// 定时
// ===========================================================================

static void tick_status_right() {
    if(!g_status_right) return;
    static uint32_t next_ms = 0;
    uint32_t now = lv_tick_get();
    if((int32_t)(now - next_ms) < 0) return;
    next_ms = now + 10000;
    lv_label_set_text(g_status_right,
                      (clock_label() + " " + wifi_status_label() + " " + battery_percent_label())
                          .c_str());
}

static void tick_status_left() {
    if(!g_status) return;
    std::string s = "长按 ✕ 设置 · △ 退出";
    if(typix_ime().active() && typix_ime().composing())
        s = "输入中 · Ctrl+Space 切输入法";
    else if(typix_ime().active())
        s = "输入法开 · Ctrl+Space 关闭";
    if(lv_label_get_text(g_status) != s) lv_label_set_text(g_status, s.c_str());
}

static void tick_header_status() {
    if(!g_hdr_right || g_hdr_status.empty()) return;
    if(g_hdr_status_until && (int32_t)(lv_tick_get() - g_hdr_status_until) >= 0) {
        g_hdr_status.clear();
        g_hdr_status_until = 0;
        lv_label_set_text(g_hdr_right, "");
    }
}

// 小智浮层的过桥:把本文件的 static(root/字体/配色/尺寸)交给共用的 voice_overlay
// (pjournal 树 src/voice_overlay.cpp,13 个 app 一份)。
static voice_overlay::Style chat_voice_style() {
    voice_overlay::Style st;
    st.root = g_root;
    st.font = g_ui_font;
    st.bg = g_theme.bg;
    st.fg = g_theme.fg;
    st.muted = g_theme.muted;
    st.screen_w = screen_w();
    st.screen_h = screen_h();
    st.bottom = status_bar_y() - ui_px(4);  // 和 chrome_bottom 一个意思(本文件没抽那个名)
    st.px = ui_px;
    // 设置页是整屏另一套界面,浮层别跨上去。聊天页照画。
    st.blocked = [] { return g_settings_box != nullptr; };
    return st;
}

void chat_ui_tick() {
    // 小智浮层(长按空格 / 顶排 △ 叫起来的那个):照 daemon 写在 state/phase 里的短词画。
    voice_overlay::tick(chat_voice_style());

    // 不看当前在哪个视图:在设置页里打断/清空之后,总得有人把这条请求收掉,
    // 否则 g_sending 一直挂着,回到聊天页才继续 —— 中间那段时间界面是「假的生成中」。
    if(g_sending) {
        if(current_model()->kind == ProviderKind::Xiaozhi) pump_xiaozhi();
        else pump_http();
    } else {
        // 空闲时也抽一下小智的事件队列(状态变化、掉线重连)
        XzEvent ev;
        while(xz_poll(ev))
            if(ev.kind == XzEventKind::Status) set_header_status(ev.text);
    }

    // 语音识别的结果落到输入框
    std::string verr;
    voice_hold_poll((g_ta && (g_view == View::Chat || g_view == View::Edit)) ? g_ta : nullptr,
                    verr);
    if(!verr.empty()) set_header_status(verr);
    if(voice_active() && g_view == View::Chat && !g_sending)
        set_header_status(voice_status_text());

    tick_status_right();
    tick_status_left();
    tick_header_status();

    if(g_osd_until && (int32_t)(lv_tick_get() - g_osd_until) >= 0) backlight_osd_hide();
}

// ===========================================================================
// 触摸
// ===========================================================================

void chat_ui_tap(int x, int y, lv_obj_t *obj) {
    // 背光浮层挡着的时候,点一下先收掉它
    if(g_osd_until) {
        backlight_osd_hide();
        return;
    }
    if(obj) {
        for(lv_obj_t *o = obj; o; o = lv_obj_get_parent(o)) {
            void *ud = lv_obj_get_user_data(o);
            if(!ud) continue;
            if(o == g_send_btn) {
                do_send();
                return;
            }
            if(g_view == View::Settings) {
                g_row_sel = *(int *)ud;
                settings_key('\n');
                return;
            }
            if(g_view == View::ModelPick) {
                g_row_sel = *(int *)ud;
                model_pick_key('\n');
                return;
            }
        }
    }
    // 输入框不用管:按键是 linux_input 直接派发进来的,不依赖 LVGL 的焦点。
    (void)x;
    (void)y;
}

// ===========================================================================
// linux_input.cpp 要的那几个符号
// ===========================================================================

extern "C" void app_ui_handle_key(int key) {
    // 小智浮层贴在屏幕最上面,返回键先收它(会话在 daemon 那边照跑)。
    if(voice_overlay::handle_key(key)) return;
    // 背光浮层是非模态的:不是 Esc 就先收掉再照常下发
    if(g_osd_until) {
        backlight_osd_hide();
        if(key == 27) return;
    }

    if(key == KEY_BACKLIGHT_UP || key == KEY_BACKLIGHT_DOWN) {
        backlight_osd_step(key == KEY_BACKLIGHT_UP ? 1 : -1);
        return;
    }

    // △:任何界面都退出回启动器。这是唯一的退出路径。
    if(key == KEY_BACK_TO_LAUNCHER) {
        g_should_quit = true;
        return;
    }

    // 长按 ✕:开设置(不提供电源菜单)。已经在设置里就当「返回聊天」。
    if(key == KEY_POWER) {
        if(g_view == View::Chat) {
            typix_ime().set_active(false);
            g_view = View::Settings;
            g_row_sel = 0;
        } else {
            g_view = View::Chat;
        }
        if(g_ime_bar) lv_obj_add_flag(g_ime_bar, LV_OBJ_FLAG_HIDDEN);
        render();
        return;
    }

    switch(g_view) {
    case View::Chat: chat_key(key); break;
    case View::Settings: settings_key(key); break;
    case View::ModelPick: model_pick_key(key); break;
    case View::Edit: edit_key(key); break;
    case View::Xz: xz_key(key); break;
    }
}

extern "C" void app_ui_request_quit() { g_should_quit = true; }

extern "C" bool app_ui_is_main_screen() { return g_view == View::Chat; }

// 长按空格说话。输入法开着的时候空格归 rime,不动麦。
// 退格抹掉 tty 已经打进输入框的空格、开录、松手收尾都在 voice_hold 里(和日记那几家
// 共用一份),这里只判「此刻这个框算不算能听写的输入框」。
extern "C" bool app_ui_voice_hold_begin() {
    if(g_view != View::Chat || !g_ta) return false;
    if(typix_ime().active()) return false;
    return voice_hold_begin();
}

extern "C" void app_ui_voice_hold_end() { voice_hold_end(); }

// ===========================================================================
// 入口
// ===========================================================================

bool chat_ui_should_quit() { return g_should_quit; }

void chat_ui_create() {
    apply_theme_values();
    g_root = lv_screen_active();
    lv_obj_remove_style_all(g_root);
    reload_fonts();

    typix_ime().begin();
    typix_ime().set_width_fn([](const char *text) -> int {
        if(!text) return 0;
        const lv_font_t *f = g_ui_font ? g_ui_font : LV_FONT_DEFAULT;
        return (int)lv_text_get_width(text, (uint32_t)strlen(text), f, 0);
    });

    chat_session_load(g_hist);
    // 上一轮写到一半就退出了:末尾那条空的助手消息别留着
    while(!g_hist.empty() && g_hist.back().content.empty()) g_hist.pop_back();

    if(current_model()->kind == ProviderKind::Xiaozhi) xz_start();

    render();
}
