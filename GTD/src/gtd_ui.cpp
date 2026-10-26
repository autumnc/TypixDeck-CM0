#include "gtd_ui.h"

#include "backlight.h"
#include "typix_ime.h"
#include "typix_voice.h"
#include "font_manager.h"
#include "json_parser.h"
#include "key_codes.h"
#include "safe_file.h"
#include "settings.h"
#include "text_utils.h"
#include "voice_hold.h"
#include "voice_overlay.h"
#include "wifi_manager.h"

#include <lvgl.h>
#include <src/misc/lv_text_private.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <functional>
#include <map>
#include <net/if.h>
#include <set>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

// ===========================================================================
// 主题:和 pjournal 的 app_ui.cpp / 启动器是同一张表
// ===========================================================================
// 三边读的是同一份设置(~/.pjournal-lvgl/settings/theme),主题一改要一起变,所以
// 这张表只能各抄一份。这是本工程刻意重复的东西;pjournal 以后加主题,这里也要跟着加。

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
static lv_font_t *g_ime_font = nullptr;

// 输入线程(evdev 那条路)里按 Ctrl+Q 会写它,主循环每 5ms 读一次,必须是原子量
static std::atomic<bool> g_should_quit{false};

// 浮层(背光提示)的句柄和截止时刻。render() 一刀清空 g_root,所以那里会把它们一并
// 置空;实现见下面各自的章节,这里先立出来给 render 用。
static lv_obj_t *g_bl_osd = nullptr;
static lv_obj_t *g_bl_osd_fill = nullptr;
static lv_obj_t *g_bl_osd_pct = nullptr;
static uint32_t g_bl_osd_until = 0;

// ---- 前向声明 --------------------------------------------------------------
static void render();
static void handle_key(int key);
static void draw_backlight_osd();
static void backlight_osd_hide();
static void leave_to_launcher();
static int gtd_days_in_month(int year, int month);

// ===========================================================================
// 触摸点击目标
// ===========================================================================
// 列表行这类「点了就等于选中它再回车」的目标,动作直接挂在画出来的那个 lv_obj 上
// (借 user_data 存),点击时从被点中的控件往上找第一个带动作的祖先。命中判断交给
// LVGL 自己算,省得在每个渲染函数里把行坐标再抄一遍——抄一遍迟早跟画出来的对不上。
using TapFn = std::function<void(int x, int y)>;

static void tap_free_cb(lv_event_t *e) {
    lv_obj_t *obj = (lv_obj_t *)lv_event_get_target(e);
    delete (TapFn *)lv_obj_get_user_data(obj);
    lv_obj_set_user_data(obj, nullptr);
}

static void tap_on(lv_obj_t *obj, TapFn fn) {
    if(!obj) return;
    lv_obj_set_user_data(obj, new TapFn(std::move(fn)));
    lv_obj_add_event_cb(obj, tap_free_cb, LV_EVENT_DELETE, nullptr);
}

static TapFn *tap_find(lv_obj_t *obj) {
    for(lv_obj_t *o = obj; o; o = lv_obj_get_parent(o)) {
        TapFn *fn = (TapFn *)lv_obj_get_user_data(o);
        if(fn) return fn;
    }
    return nullptr;
}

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

static lv_obj_t *label(lv_obj_t *parent, const std::string &text, int x, int y,
                       int w = LV_SIZE_CONTENT, int h = LV_SIZE_CONTENT) {
    if(h != LV_SIZE_CONTENT) h = ui_px(h);
    return label_raw(parent, text, x, ui_px(y), w, h);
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

static lv_obj_t *box(lv_obj_t *parent, int x, int y, int w, int h, bool selected = false) {
    return box_raw(parent, x, ui_px(y), w, ui_px(h), selected);
}

static void base_style(lv_obj_t *obj) {
    lv_obj_set_style_bg_color(obj, g_theme.bg, 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(obj, g_theme.fg, 0);
    lv_obj_set_style_border_color(obj, g_theme.fg, 0);
    lv_obj_set_style_outline_width(obj, 0, 0);
}

// 状态栏高度跟着 UI 字体走,换字号也不会把字的下半截切掉
static int status_bar_h() {
    int lh = lv_font_get_line_height(g_ui_font ? g_ui_font : LV_FONT_DEFAULT);
    if(lh < 16) lh = 16;
    return lh + 8;
}
static int status_bar_y() { return screen_h() - 4 - status_bar_h(); }
// 正文能占到的最下边(状态栏上方再留一点空白)
static int chrome_bottom() { return status_bar_y() - 4; }

// 入参和调用方画行用的常量一样是基准像素,这里自己换算,免得两边各算一次对不上。
static int visible_rows_from(int top_y, int row_h, int min_rows = 1) {
    int rows = (chrome_bottom() - ui_px(top_y)) / ui_px(row_h);
    return rows < min_rows ? min_rows : rows;
}

struct DlgLine {
    std::string text;
    bool muted;
};

// 屏中央的几行小对话框(删除确认等)。宽高都跟着界面字号走,这样字号调到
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

static void draw_confirm_overlay(const std::string &title, const std::string &action) {
    dialog_box({{title, false}, {action, false}, {"Esc/q取消", true}});
}

// 左侧那串提示按右边(时间/输入法/WiFi/电量)实际占的宽度收窄。两块文字原来是各自
// 铺满整条的标签,字号一大左边就压到右边时间上。右边内容自己会变宽变窄(中英切换、
// 电量位数),所以 gtd_ui_tick 改完右边文案也要再调一次。
static void status_trim_left() {
    if(!g_status || !g_status_right) return;
    lv_obj_update_layout(g_status_right);
    int w = screen_w() - 16 - lv_obj_get_width(g_status_right) - ui_px(8);
    if(w < 0) w = 0;
    if(lv_obj_get_width(g_status) != w) lv_obj_set_width(g_status, w);
}

// right 非空时在状态栏右侧另起一个靠右对齐的标签(时间 + 输入法 + WiFi + 电池)
static void draw_status_bar(const std::string &left = "", bool align_right = false,
                            const std::string &right = "") {
    int y = status_bar_y();
    int h = status_bar_h();
    // y/h 是按屏高算出来的实际像素,不能再过一层 ui_px,否则字号一大会把整条状态栏
    // 推到屏外。
    //
    // 顶边线单独画一条整屏宽的实心薄条:左右两串文字都要各自收窄(左侧要给右边让位),
    // 线挂在任何一串文字上都会跟着它断开一截。
    lv_obj_t *rule = box_raw(g_root, 8, y, screen_w() - 16, 1, false);
    lv_obj_set_style_border_width(rule, 0, 0);
    lv_obj_set_style_bg_color(rule, g_theme.fg, 0);

    g_status_right = nullptr;
    if(!right.empty()) {
        g_status_right = label_raw(g_root, right, 8, y, 1000, h);
        lv_obj_set_style_text_align(g_status_right, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_style_pad_top(g_status_right, 4, 0);
    }
    g_status = label_raw(g_root, left, 8, y, screen_w() - 16, h);
    lv_obj_set_style_text_align(g_status, align_right ? LV_TEXT_ALIGN_RIGHT : LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_pad_top(g_status, 4, 0);
    // 提示装不下就省略号收尾,绝不许压到右边的时间/输入法/WiFi/电量上
    lv_label_set_long_mode(g_status, LV_LABEL_LONG_DOT);
    status_trim_left();
}

// ===========================================================================
// 状态栏右侧:时间 / WiFi / 电池(和启动器主页右边完全一致)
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

static std::string clock_label() {
    time_t now = time(nullptr);
    tm local {};
    localtime_r(&now, &local);
    char buf[48];
    strftime(buf, sizeof(buf), "%H:%M", &local);
    return buf;
}

// UTF-8 首个字符的字节串(取输入法方案名首字用)
static std::string utf8_first_char(const std::string &s) {
    if(s.empty()) return std::string();
    unsigned char c = (unsigned char)s[0];
    size_t n = 1;
    if((c & 0xE0) == 0xC0) n = 2;
    else if((c & 0xF0) == 0xE0) n = 3;
    else if((c & 0xF8) == 0xF0) n = 4;
    if(n > s.size()) n = 1;
    return s.substr(0, n);
}

// [雾]半简 / [英] / EN:状态栏右侧的输入法状态,与 pjournal 编辑器那套一致
static std::string ime_status_text() {
    TypixIme &ime = typix_ime();
    if(!ime.active()) return "EN";
    if(ime.english()) return "[英]";
    std::string name = utf8_first_char(ime.schema_name());
    if(name.empty()) name = "中";
    return "[" + name + "]" + (ime.fullwidth() ? "全" : "半") + (ime.trad() ? "繁" : "简");
}

static std::string gtd_right_text() {
    return clock_label() + " " + ime_status_text() + " " + wifi_status_label() + " " +
           battery_percent_label();
}

static void status_left(const std::string &left) { draw_status_bar(left, false, gtd_right_text()); }

// ===========================================================================
// 字体(继承启动器:字号读共用设置,字体读启动器挑的那支)
// ===========================================================================

// 界面正文字体固定用这一支,和 pjournal / 启动器一样:装在谁家的 .fonts 下、甚至
// /usr/share/fonts 下都认,不写死路径。
static const char *k_ui_font_name = "Go-LavaPropo-NF-R.ttf";

// 启动器把用户挑的界面字体路径写在自己的一行小文件里(~/.typix-launcher/ui_font_file),
// 这里读同一份:启动器里选了别的字体,GTD 也跟着换。读不到 / 不认中文就退回默认那支。
static std::string ui_font_path() {
    std::string picked = trim_copy(read_whole_file(home_dir() + "/.typix-launcher/ui_font_file"));
    if(!picked.empty() && g_fonts.supports_cjk(picked)) return picked;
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
    g_ime_font = g_fonts.load(path, g_settings.ime_font_size());
    // 候选分页是按字形宽度算好的,字号一换就得作废重排
    typix_ime().set_display_width(0);

    lv_style_reset(&g_style);
    lv_style_init(&g_style);
    lv_style_set_bg_color(&g_style, g_theme.bg);
    lv_style_set_bg_opa(&g_style, LV_OPA_COVER);
    lv_style_set_text_color(&g_style, g_theme.fg);
    if(g_ui_font) lv_style_set_text_font(&g_style, g_ui_font);
    if(g_root) lv_obj_add_style(g_root, &g_style, 0);
}

static void apply_theme_values() {
    const ThemeDef &t = *theme_def(g_settings.theme());
    g_theme = {lv_color_hex(t.bg), lv_color_hex(t.fg), lv_color_hex(t.muted),
               lv_color_hex(t.accent), lv_color_hex(t.heading)};
}

// ===========================================================================
// GTD 界面状态
// ===========================================================================

enum class GtdMode {
    List,
    Add,
    Detail,
    Filter,
    Rename,
    Confirm,
    AddProject,
    RenameProject,
    Picker,
    Calendar,
    Help,
    Note,
    ContextMgr,
    TagMgr,
    AddContext,
    AddTag,
    RenameContext,
    RenameTag,
    Summary,
    Archive,
};

enum class GtdConfirm { None, Task, Tasks, Project, Context, Tag, ArchiveMonth };

// GTD 的全部界面状态。数据本身放在 data(与 ESP32 的 gtd.json 同构)。
struct GtdState {
    int view = 0;
    int sel = 0;
    int scroll = 0;
    GtdMode mode = GtdMode::List;
    GtdMode helpPrev = GtdMode::List;
    GtdMode summaryPrev = GtdMode::List;
    bool summaryGlobal = true;  // s = 单任务摘要(同 ESP32),S = 全局统计
    GtdConfirm confirm = GtdConfirm::None;
    GtdMode confirmReturn = GtdMode::List;
    JsonValue data;
    std::vector<int> filtered;    // 可见任务的 tasks 数组下标(按显示顺序)
    std::vector<int> depth;       // 与 filtered 平行:树深
    std::vector<int> visPos;      // 与 filtered 平行:在 treeOrder 中的位置
    std::vector<int> treeOrder;   // 完整树的任务下标
    std::vector<int> treeDepth;   // 完整树的深度
    std::set<int> folded;         // 折叠的 treeOrder 位置
    int detailIdx = -1;           // tasks 数组下标
    int detailField = 0;
    int detailScroll = 0;         // 详情页当前显示的第一个字段(字号一大 9 行就装不下)
    int insertAfter = -1;
    std::string pendingParent;
    std::string pendingProject;
    std::string filterText;
    std::string filterContext;
    std::vector<std::string> filterTags;
    std::set<std::string> multiSel;  // 选中的任务 id
    int multiAnchor = -1;
    std::vector<std::string> projectList;
    int projectDrill = -1;
    std::vector<std::pair<std::string, std::string>> pickerOpts;  // value, 显示文本
    int pickerSel = 0;
    int pickerScroll = 0;
    int pickerField = -1;
    std::set<int> pickerToggled;
    int calYear = 2026;
    int calMonth = 1;
    int calSelDay = 1;
    std::vector<std::string> contextList;
    std::vector<std::string> tagList;
    int ctxSel = 0;
    int tagSel = 0;
    int helpScroll = 0;
    int summaryScroll = 0;
    std::vector<std::string> archiveMonths;
    std::vector<int> archiveCounts;
    int archiveSel = 0;
    bool archiveBrowsing = false;
    std::string archiveViewMonth;
    std::vector<JsonValue> archiveTasks;
    int archiveViewSel = 0;
    std::string renameTarget;  // 被重命名的 context/tag/project
    std::string confirmTitle;
    std::string confirmAction;
    lv_obj_t *input = nullptr;  // 文本输入模式共用的 textarea
    std::string notice;         // 一次性状态提示
};
static GtdState g_gtd;

// 「有输入行」的那几个模式各自的状态栏提示。语音听写会把状态栏借走一会儿,还给界面
// 的时候得知道原本写的是什么 —— 所以这几串在这里各留一份,render() 也照着它走。
static std::string gtd_input_left_hint() {
    switch(g_gtd.mode) {
    case GtdMode::Note: return "GTD 备注  Ctrl+Enter保存 Esc取消";
    case GtdMode::Add:
    case GtdMode::AddProject:
    case GtdMode::AddContext:
    case GtdMode::AddTag: return "GTD 输入  Enter确认 Esc取消 Ctrl+Space输入法";
    case GtdMode::Filter: return "GTD 筛选  Enter确认 Esc清除并返回";
    case GtdMode::Rename:
    case GtdMode::RenameProject:
    case GtdMode::RenameContext:
    case GtdMode::RenameTag: return "GTD 重命名  Enter确认 Esc取消";
    default: return "GTD";
    }
}

// 数据目录独立于 pjournal:任务数据跟日记分开存,互不影响。
static std::string gtd_dir() {
    return home_dir() + "/.typix-gtd";
}

static std::string gtd_file() {
    return gtd_dir() + "/gtd.json";
}

static std::string gtd_archive_dir() {
    return gtd_dir() + "/archive";
}

static const char *k_gtd_views[] = {"收集箱", "下一步", "等待", "项目", "已完成"};
static const char *k_gtd_status[] = {"todo", "doing", "done", "waiting"};
static const char *k_gtd_status_disp[] = {"待办", "进行中", "已完成", "等待中"};
static const char *k_gtd_priority[] = {"A", "B", "C"};
static const char *k_gtd_priority_disp[] = {"A 高", "B 中", "C 低"};

// 详情页字段。type: s 文本 p 优先级 t 状态 j 项目 d 日期 c 情境 g 标签 n 进度 m 备注
struct GtdField {
    const char *label;
    const char *key;
    char type;
};

static const GtdField k_gtd_fields[] = {
    {"标题", "title", 's'},      {"优先级", "priority", 'p'}, {"状态", "status", 't'},
    {"项目", "project", 'j'},    {"截止日期", "due", 'd'},     {"情境", "context", 'c'},
    {"标签", "tags", 'g'},       {"进度", "progress", 'n'},    {"备注", "note", 'm'},
};
static const int k_gtd_field_count = (int)(sizeof(k_gtd_fields) / sizeof(k_gtd_fields[0]));

static const char *k_gtd_help[] = {
    "── 列表 ──",
    "↑↓     上下移动",
    "j/k    上移/下移任务",
    "h/l    提/降层级",
    "z/Z    折叠/展开 · 全部折叠展开",
    "a      同级添加(继承父/项目)",
    "i      添加子任务",
    "r      重命名",
    "Enter  详情",
    "Space  切换状态",
    "Shift+↑↓ 多选",
    "d      删除(多选时批量)",
    "←/→    切换视图",
    "1-5    切换视图",
    "/      筛选",
    "c/t    情境/标签管理",
    "s      任务摘要  S 全局统计",
    "A      归档管理",
    "n      新建项目  r 重命名项目  d 删除项目",
    "?      本帮助",
    "",
    "── 详情 ──",
    "↑↓     上下字段",
    "Enter  编辑字段",
    "Space  切换状态/优先级",
    "s      任务摘要  S 全局统计",
    "Esc    返回",
    "",
    "── 通用 ──",
    "Esc/q  返回/取消",
    "?      帮助",
};

static std::string today_string() {
    time_t now = time(nullptr);
    tm local {};
    localtime_r(&now, &local);
    char buf[16];
    strftime(buf, sizeof(buf), "%Y-%m-%d", &local);
    return buf;
}

static std::string make_id() {
    time_t now = time(nullptr);
    return std::to_string((long long)now) + "_" + std::to_string(rand() % 10000);
}

// ===========================================================================
// GTD 数据层
// ===========================================================================

static void gtd_save() {
    ensure_dir_path(gtd_dir());
    JsonValue::saveToFile(gtd_file(), g_gtd.data);
}

static bool gtd_match_view(const JsonValue &task, int view) {
    std::string status = task["status"].asString("todo");
    if(view == 0) return status == "todo";
    if(view == 1) return status == "doing";
    if(view == 2) return status == "waiting";
    if(view == 3) return !task["project"].asString().empty();
    if(view == 4) return status == "done";
    return false;
}

static JsonValue gtd_new_task(const std::string &title, const std::string &status,
                              const std::string &parent, const std::string &project) {
    JsonValue t = JsonValue::object();
    t.set("id", make_id());
    t.set("title", title);
    t.set("priority", "B");
    t.set("status", status);
    t.set("due", "");
    t.set("progress", 0);
    t.set("note", "");
    t.set("context", "");
    t.set("tags", JsonValue::array());
    t.set("project", project);
    t.set("parent", parent);
    t.set("created", today_string());
    t.set("completed", "");
    return t;
}

static void gtd_push_unique(std::vector<std::string> &dst, const std::string &v) {
    if(v.empty()) return;
    for(auto &x : dst)
        if(x == v) return;
    dst.push_back(v);
}

static void gtd_build_project_list() {
    g_gtd.projectList.clear();
    auto &projs = g_gtd.data["projects"];
    if(projs.isArray())
        for(int i = 0; i < (int)projs.size(); ++i) gtd_push_unique(g_gtd.projectList, projs[i].asString());
    auto &tasks = g_gtd.data["tasks"];
    if(tasks.isArray())
        for(int i = 0; i < (int)tasks.size(); ++i)
            gtd_push_unique(g_gtd.projectList, tasks[i]["project"].asString());
}

static void gtd_build_context_list() {
    g_gtd.contextList.clear();
    auto &arr = g_gtd.data["contexts"];
    if(arr.isArray())
        for(int i = 0; i < (int)arr.size(); ++i) gtd_push_unique(g_gtd.contextList, arr[i].asString());
    auto &tasks = g_gtd.data["tasks"];
    if(tasks.isArray())
        for(int i = 0; i < (int)tasks.size(); ++i)
            gtd_push_unique(g_gtd.contextList, tasks[i]["context"].asString());
}

static void gtd_build_tag_list() {
    g_gtd.tagList.clear();
    auto &arr = g_gtd.data["tags"];
    if(arr.isArray())
        for(int i = 0; i < (int)arr.size(); ++i) gtd_push_unique(g_gtd.tagList, arr[i].asString());
    auto &tasks = g_gtd.data["tasks"];
    if(tasks.isArray()) {
        for(int i = 0; i < (int)tasks.size(); ++i) {
            auto &tt = tasks[i]["tags"];
            if(!tt.isArray()) continue;
            for(int j = 0; j < (int)tt.size(); ++j) gtd_push_unique(g_gtd.tagList, tt[j].asString());
        }
    }
}

static void gtd_tree_walk(const std::vector<int> &scope, std::set<int> &used, int pos, int depth) {
    used.insert(pos);
    g_gtd.treeOrder.push_back(scope[pos]);
    g_gtd.treeDepth.push_back(depth);
    auto &tasks = g_gtd.data["tasks"];
    std::string pid = tasks[scope[pos]]["id"].asString();
    for(int ci = 0; ci < (int)scope.size(); ++ci) {
        if(used.count(ci)) continue;
        if(tasks[scope[ci]]["parent"].asString() != pid) continue;
        gtd_tree_walk(scope, used, ci, depth + 1);
    }
}

static void gtd_build_tree(const std::vector<int> &scope) {
    g_gtd.treeOrder.clear();
    g_gtd.treeDepth.clear();
    auto &tasks = g_gtd.data["tasks"];
    std::set<std::string> ids;
    for(int fi : scope) ids.insert(tasks[fi]["id"].asString());
    std::set<int> used;
    for(int i = 0; i < (int)scope.size(); ++i) {
        std::string pid = tasks[scope[i]]["parent"].asString();
        if(!pid.empty() && ids.count(pid)) continue;
        gtd_tree_walk(scope, used, i, 0);
    }
    // 父 id 成环或指向 scope 外的孤立节点兜底
    for(int i = 0; i < (int)scope.size(); ++i)
        if(!used.count(i)) gtd_tree_walk(scope, used, i, 0);
}

// 按 folded 把完整树压成可见列表
static void gtd_rebuild_visible() {
    g_gtd.filtered.clear();
    g_gtd.depth.clear();
    g_gtd.visPos.clear();
    int skipDepth = -1;
    for(int i = 0; i < (int)g_gtd.treeOrder.size(); ++i) {
        int d = g_gtd.treeDepth[i];
        if(skipDepth >= 0) {
            if(d > skipDepth) continue;
            skipDepth = -1;
        }
        g_gtd.filtered.push_back(g_gtd.treeOrder[i]);
        g_gtd.depth.push_back(d);
        g_gtd.visPos.push_back(i);
        if(g_gtd.folded.count(i)) skipDepth = d;
    }
}

static bool gtd_in_project_drill() {
    return g_gtd.view == 3 && g_gtd.projectDrill >= 0 &&
           g_gtd.projectDrill < (int)g_gtd.projectList.size();
}

// 项目列表页(视图 3 且没进项目)与列表页是两种不同的界面,分开判
static bool gtd_project_list_page() {
    return g_gtd.view == 3 && g_gtd.projectDrill < 0;
}

static void gtd_clamp_sel() {
    if(g_gtd.sel >= (int)g_gtd.filtered.size()) g_gtd.sel = (int)g_gtd.filtered.size() - 1;
    if(g_gtd.sel < 0) g_gtd.sel = 0;
}

// 升降层级会挪动任务在树里的位置,而 sel 是 filtered 的下标。改完 parent 后
// 按 id 把光标拣回同一个任务上,不然连按 l 会一级一级作用到别人身上。
static void gtd_reselect(const std::string &id) {
    auto &tasks = g_gtd.data["tasks"];
    for(int i = 0; i < (int)g_gtd.filtered.size(); ++i)
        if(tasks[g_gtd.filtered[i]]["id"].asString() == id) {
            g_gtd.sel = i;
            return;
        }
}

static void gtd_rebuild() {
    if(g_gtd.data.isNull() || !g_gtd.data.has("tasks") || !g_gtd.data["tasks"].isArray()) {
        g_gtd.data = JsonValue::object();
        g_gtd.data.set("tasks", JsonValue::array());
        g_gtd.data.set("projects", JsonValue::array());
        g_gtd.data.set("contexts", JsonValue::array());
        g_gtd.data.set("tags", JsonValue::array());
    }
    if(g_gtd.view == 3) gtd_build_project_list();
    bool drilled = gtd_in_project_drill();
    auto &tasks = g_gtd.data["tasks"];
    std::string proj = drilled ? g_gtd.projectList[g_gtd.projectDrill] : std::string();
    std::vector<int> scope;
    for(int i = 0; i < (int)tasks.size(); ++i) {
        auto &t = tasks[i];
        if(t.isNull() || !gtd_match_view(t, g_gtd.view)) continue;
        if(drilled && t["project"].asString() != proj) continue;
        if(!g_gtd.filterText.empty()) {
            if(t["title"].asString().find(g_gtd.filterText) == std::string::npos &&
               t["note"].asString().find(g_gtd.filterText) == std::string::npos)
                continue;
        }
        if(!g_gtd.filterContext.empty() && t["context"].asString() != g_gtd.filterContext) continue;
        if(!g_gtd.filterTags.empty()) {
            auto &tt = t["tags"];
            bool all = true;
            for(auto &ft : g_gtd.filterTags) {
                bool found = false;
                if(tt.isArray())
                    for(int j = 0; j < (int)tt.size(); ++j)
                        if(tt[j].asString() == ft) { found = true; break; }
                if(!found) { all = false; break; }
            }
            if(!all) continue;
        }
        scope.push_back(i);
    }
    if(drilled) {
        gtd_build_tree(scope);
    } else {
        g_gtd.treeOrder = scope;
        g_gtd.treeDepth.assign(scope.size(), 0);
        g_gtd.folded.clear();
    }
    gtd_rebuild_visible();
    if(!gtd_project_list_page()) gtd_clamp_sel();
}

static void gtd_load() {
    ensure_dir_path(gtd_dir());
    JsonValue v = JsonValue::loadFromFile(gtd_file());
    if(v.isNull() || !v.has("tasks") || !v["tasks"].isArray()) {
        g_gtd.data = JsonValue::object();
        g_gtd.data.set("tasks", JsonValue::array());
    } else {
        g_gtd.data = v;
        // 清掉历史上损坏产生的 null 项
        auto &tasks = g_gtd.data["tasks"];
        int w = 0;
        for(int i = 0; i < (int)tasks.size(); ++i)
            if(!tasks[i].isNull()) tasks.elements[w++] = tasks[i];
        tasks.elements.resize(w);
    }
    if(!g_gtd.data.has("projects") || !g_gtd.data["projects"].isArray())
        g_gtd.data.set("projects", JsonValue::array());
    if(!g_gtd.data.has("contexts") || !g_gtd.data["contexts"].isArray())
        g_gtd.data.set("contexts", JsonValue::array());
    if(!g_gtd.data.has("tags") || !g_gtd.data["tags"].isArray())
        g_gtd.data.set("tags", JsonValue::array());
    g_gtd.view = 0;
    g_gtd.sel = 0;
    g_gtd.scroll = 0;
    g_gtd.mode = GtdMode::List;
    g_gtd.projectDrill = -1;
    g_gtd.detailIdx = -1;
    g_gtd.folded.clear();
    g_gtd.multiSel.clear();
    g_gtd.multiAnchor = -1;
    g_gtd.filterText.clear();
    g_gtd.filterContext.clear();
    g_gtd.filterTags.clear();
    gtd_rebuild();
}

// ── 归档 ─────────────────────────────────────────────────────────────────

static std::string gtd_current_month() {
    time_t now = time(nullptr);
    tm local {};
    localtime_r(&now, &local);
    char buf[16];
    strftime(buf, sizeof(buf), "%Y-%m", &local);
    return buf;
}

static void gtd_auto_archive() {
    std::string cur = gtd_current_month();
    if(g_gtd.data["lastArchive"].asString() == cur) return;
    ensure_dir_path(gtd_archive_dir());
    auto &tasks = g_gtd.data["tasks"];
    std::map<std::string, std::vector<int>> byMonth;
    for(int i = 0; i < (int)tasks.size(); ++i) {
        if(tasks[i]["status"].asString("todo") != "done") continue;
        std::string completed = tasks[i]["completed"].asString();
        if(completed.size() < 7) continue;
        std::string month = completed.substr(0, 7);
        if(month >= cur) continue;
        byMonth[month].push_back(i);
    }
    bool any = false;
    std::vector<int> removeIdx;
    for(auto &kv : byMonth) {
        std::string path = gtd_archive_dir() + "/" + kv.first + ".json";
        JsonValue arc = JsonValue::loadFromFile(path);
        if(arc.isNull() || !arc.has("tasks") || !arc["tasks"].isArray()) {
            arc = JsonValue::object();
            arc.set("tasks", JsonValue::array());
            arc.set("archiveDate", kv.first);
        }
        for(int idx : kv.second) arc["tasks"].pushBack(tasks[idx]);
        JsonValue::saveToFile(path, arc);
        for(int idx : kv.second) removeIdx.push_back(idx);
        any = true;
    }
    std::sort(removeIdx.rbegin(), removeIdx.rend());
    for(int idx : removeIdx)
        if(idx >= 0 && idx < (int)tasks.elements.size())
            tasks.elements.erase(tasks.elements.begin() + idx);
    g_gtd.data.set("lastArchive", cur);
    if(any) gtd_save();
}

static void gtd_load_archive_months() {
    g_gtd.archiveMonths.clear();
    g_gtd.archiveCounts.clear();
    ensure_dir_path(gtd_archive_dir());
    DIR *d = opendir(gtd_archive_dir().c_str());
    if(!d) return;
    struct dirent *e;
    while((e = readdir(d)) != nullptr) {
        std::string name = e->d_name;
        if(name.size() != 12 || name.substr(7) != ".json") continue;
        if(name[4] != '-') continue;
        JsonValue arc = JsonValue::loadFromFile(gtd_archive_dir() + "/" + name);
        int n = 0;
        if(!arc.isNull() && arc["tasks"].isArray()) n = (int)arc["tasks"].size();
        g_gtd.archiveMonths.push_back(name.substr(0, 7));
        g_gtd.archiveCounts.push_back(n);
    }
    closedir(d);
    // 文件名形如 YYYY-MM,按月份降序(新的在前)
    for(size_t i = 0; i + 1 < g_gtd.archiveMonths.size(); ++i)
        for(size_t j = i + 1; j < g_gtd.archiveMonths.size(); ++j)
            if(g_gtd.archiveMonths[j] > g_gtd.archiveMonths[i]) {
                std::swap(g_gtd.archiveMonths[i], g_gtd.archiveMonths[j]);
                std::swap(g_gtd.archiveCounts[i], g_gtd.archiveCounts[j]);
            }
}

static void gtd_load_archive_month(const std::string &month) {
    g_gtd.archiveTasks.clear();
    JsonValue arc = JsonValue::loadFromFile(gtd_archive_dir() + "/" + month + ".json");
    if(arc.isNull() || !arc["tasks"].isArray()) return;
    for(int i = 0; i < (int)arc["tasks"].size(); ++i) g_gtd.archiveTasks.push_back(arc["tasks"][i]);
}

static std::string gtd_export_md() {
    std::string md = "# GTD 任务列表\n\n";
    auto &tasks = g_gtd.data["tasks"];
    if(!tasks.isArray()) return md;
    for(int i = 0; i < (int)tasks.size(); ++i) {
        auto &t = tasks[i];
        std::string status = t["status"].asString("todo");
        std::string pri = t["priority"].asString();
        const char *mark = "[ ]";
        if(status == "doing") mark = "[>]";
        else if(status == "done") mark = "[x]";
        else if(status == "waiting") mark = "[~]";
        md += "- " + std::string(mark) + " " + t["title"].asString();
        if(!pri.empty()) md += " **" + pri + "**";
        md += "\n";
    }
    return md;
}

// ===========================================================================
// GTD 图标(与 ESP32 版逐字对齐)
// ===========================================================================

// 状态图标:ESP32 用的是 [→]/[✓]/[~]/[ ],Go-Lava 那支字体三个字形都覆盖。
static const char *gtd_status_mark(const std::string &s) {
    if(s == "done") return "[✓]";
    if(s == "doing") return "[→]";
    if(s == "waiting") return "[~]";
    return "[ ]";
}

// 进度 0-100 → 五挡图标(U+F0F64 空,U+F0A9F/U+F0AA1/U+F0AA3/U+F0AA5 = 2/8、4/8、6/8、8/8),
// 取最接近的那一挡(0→空,25→2/8,50→4/8,75→6/8,100→8/8)。老数据里的中间值也能对上挡。
static const char *progress_icon(int pct) {
    static const char *icons[5] = {"\xf3\xb0\xbd\xa4", "\xf3\xb0\xaa\x9f", "\xf3\xb0\xaa\xa1",
                                   "\xf3\xb0\xaa\xa3", "\xf3\xb0\xaa\xa5"};
    if(pct <= 0) return icons[0];
    int lvl = (pct * 2 + 25) / 50;
    if(lvl > 4) lvl = 4;
    return icons[lvl];
}

static const int k_gtd_prog_vals[] = {0, 25, 50, 75, 100};
static constexpr int k_gtd_prog_count = (int)(sizeof(k_gtd_prog_vals) / sizeof(k_gtd_prog_vals[0]));

// ===========================================================================
// GTD 操作
// ===========================================================================

static void gtd_cycle_status(JsonValue &task) {
    std::string s = task["status"].asString("todo");
    if(s == "todo") s = "doing";
    else if(s == "doing") s = "done";
    else if(s == "done") s = "waiting";
    else s = "todo";
    task.set("status", s);
    task.set("completed", s == "done" ? today_string() : "");
}

static void gtd_remember_project(const std::string &name) {
    if(name.empty()) return;
    auto &projs = g_gtd.data["projects"];
    for(int i = 0; i < (int)projs.size(); ++i)
        if(projs[i].asString() == name) return;
    projs.pushBack(JsonValue(name));
}

static void gtd_remember_named(const char *arrayKey, const std::string &name) {
    if(name.empty()) return;
    auto &arr = g_gtd.data[arrayKey];
    for(int i = 0; i < (int)arr.size(); ++i)
        if(arr[i].asString() == name) return;
    arr.pushBack(JsonValue(name));
}

// 这个项目下还有几个任务(删项目前的非空检查,ESP32 也是这么拦的)
static int gtd_project_task_count(const std::string &name) {
    int n = 0;
    auto &tasks = g_gtd.data["tasks"];
    for(int i = 0; i < (int)tasks.size(); ++i)
        if(tasks[i]["project"].asString() == name) n++;
    return n;
}

static void gtd_open_picker(int fieldIdx) {
    if(g_gtd.detailIdx < 0 || g_gtd.detailIdx >= (int)g_gtd.data["tasks"].size()) return;
    auto &task = g_gtd.data["tasks"][g_gtd.detailIdx];
    const GtdField &f = k_gtd_fields[fieldIdx];
    g_gtd.pickerOpts.clear();
    g_gtd.pickerToggled.clear();
    g_gtd.pickerField = fieldIdx;
    g_gtd.pickerSel = 0;
    g_gtd.pickerScroll = 0;
    if(f.type == 'p') {
        for(int i = 0; i < 3; ++i) g_gtd.pickerOpts.push_back({k_gtd_priority[i], k_gtd_priority_disp[i]});
        std::string cur = task["priority"].asString("B");
        for(int i = 0; i < 3; ++i)
            if(std::string(k_gtd_priority[i]) == cur) g_gtd.pickerSel = i;
    } else if(f.type == 't') {
        for(int i = 0; i < 4; ++i) g_gtd.pickerOpts.push_back({k_gtd_status[i], k_gtd_status_disp[i]});
        std::string cur = task["status"].asString("todo");
        for(int i = 0; i < 4; ++i)
            if(std::string(k_gtd_status[i]) == cur) g_gtd.pickerSel = i;
    } else if(f.type == 'j') {
        gtd_build_project_list();
        // 「(无)」排在最后,和项目列表页里项目的顺序对齐(列表页本来没有这一行,
        // 它是选项目时用来清空归属的)。
        for(auto &p : g_gtd.projectList) g_gtd.pickerOpts.push_back({p, p});
        g_gtd.pickerOpts.push_back({"", "(无)"});
        std::string cur = task["project"].asString();
        for(int i = 0; i < (int)g_gtd.pickerOpts.size(); ++i)
            if(g_gtd.pickerOpts[i].first == cur) { g_gtd.pickerSel = i; break; }
    } else if(f.type == 'c') {
        gtd_build_context_list();
        g_gtd.pickerOpts.push_back({"", "(无)"});
        for(auto &c : g_gtd.contextList) g_gtd.pickerOpts.push_back({c, "@" + c});
        std::string cur = task["context"].asString();
        for(int i = 0; i < (int)g_gtd.pickerOpts.size(); ++i)
            if(g_gtd.pickerOpts[i].first == cur) { g_gtd.pickerSel = i; break; }
    } else if(f.type == 'g') {
        gtd_build_tag_list();
        for(auto &t : g_gtd.tagList) g_gtd.pickerOpts.push_back({t, "#" + t});
        auto &tt = task["tags"];
        if(tt.isArray())
            for(int i = 0; i < (int)g_gtd.pickerOpts.size(); ++i)
                for(int j = 0; j < (int)tt.size(); ++j)
                    if(g_gtd.pickerOpts[i].first == tt[j].asString()) {
                        g_gtd.pickerToggled.insert(i);
                        break;
                    }
    } else if(f.type == 'n') {
        // 进度:五档(0/25/50/75/100),一档一个图标
        int cur = task["progress"].asInt(0);
        for(int i = 0; i < k_gtd_prog_count; ++i) {
            int v = k_gtd_prog_vals[i];
            g_gtd.pickerOpts.push_back({std::to_string(v),
                                        std::string(progress_icon(v)) + " " + std::to_string(v) + "%"});
            if(v == cur) g_gtd.pickerSel = i;
        }
    }
    g_gtd.mode = GtdMode::Picker;
}

static void gtd_picker_commit() {
    if(g_gtd.detailIdx < 0 || g_gtd.pickerField < 0 || g_gtd.pickerField >= k_gtd_field_count) return;
    auto &task = g_gtd.data["tasks"][g_gtd.detailIdx];
    const GtdField &f = k_gtd_fields[g_gtd.pickerField];
    if(f.type == 'g') {
        JsonValue arr = JsonValue::array();
        for(int i : g_gtd.pickerToggled)
            if(i >= 0 && i < (int)g_gtd.pickerOpts.size()) arr.pushBack(JsonValue(g_gtd.pickerOpts[i].first));
        task.set("tags", arr);
        gtd_save();
        return;
    }
    if(g_gtd.pickerSel < 0 || g_gtd.pickerSel >= (int)g_gtd.pickerOpts.size()) return;
    std::string val = g_gtd.pickerOpts[g_gtd.pickerSel].first;
    if(f.type == 'p') {
        task.set("priority", val);
    } else if(f.type == 't') {
        task.set("status", val);
        task.set("completed", val == "done" ? today_string() : "");
    } else if(f.type == 'j') {
        task.set("project", val);
        gtd_remember_project(val);
    } else if(f.type == 'c') {
        task.set("context", val);
        gtd_remember_named("contexts", val);
    } else if(f.type == 'n') {
        task.set("progress", atoi(val.c_str()));
    }
    gtd_save();
}

static void gtd_open_calendar() {
    std::string due = g_gtd.detailIdx >= 0 ? g_gtd.data["tasks"][g_gtd.detailIdx]["due"].asString() : "";
    time_t now = time(nullptr);
    tm local {};
    localtime_r(&now, &local);
    g_gtd.calYear = local.tm_year + 1900;
    g_gtd.calMonth = local.tm_mon + 1;
    g_gtd.calSelDay = local.tm_mday;
    if(due.size() >= 10) {
        g_gtd.calYear = atoi(due.substr(0, 4).c_str());
        g_gtd.calMonth = atoi(due.substr(5, 2).c_str());
        g_gtd.calSelDay = atoi(due.substr(8, 2).c_str());
        if(g_gtd.calMonth < 1 || g_gtd.calMonth > 12) g_gtd.calMonth = 1;
    }
    int days = gtd_days_in_month(g_gtd.calYear, g_gtd.calMonth);
    if(g_gtd.calSelDay < 1 || g_gtd.calSelDay > days) g_gtd.calSelDay = 1;
    g_gtd.mode = GtdMode::Calendar;
}

static void gtd_calendar_commit(bool clear) {
    if(g_gtd.detailIdx < 0) return;
    auto &task = g_gtd.data["tasks"][g_gtd.detailIdx];
    if(clear) {
        task.set("due", "");
    } else {
        char buf[16];
        snprintf(buf, sizeof(buf), "%04d-%02d-%02d", g_gtd.calYear, g_gtd.calMonth, g_gtd.calSelDay);
        task.set("due", std::string(buf));
    }
    gtd_save();
}

static void gtd_delete_task(int taskIdx) {
    auto &tasks = g_gtd.data["tasks"];
    if(taskIdx < 0 || taskIdx >= (int)tasks.size()) return;
    tasks.elements.erase(tasks.elements.begin() + taskIdx);
}

static void gtd_delete_selected() {
    auto &tasks = g_gtd.data["tasks"];
    std::vector<int> idxs;
    for(int i = 0; i < (int)tasks.size(); ++i)
        if(g_gtd.multiSel.count(tasks[i]["id"].asString())) idxs.push_back(i);
    std::sort(idxs.rbegin(), idxs.rend());
    for(int i : idxs)
        if(i < (int)tasks.elements.size()) tasks.elements.erase(tasks.elements.begin() + i);
    g_gtd.multiSel.clear();
    g_gtd.multiAnchor = -1;
}

static void gtd_exec_confirm() {
    switch(g_gtd.confirm) {
        case GtdConfirm::Task:
            gtd_delete_task(g_gtd.detailIdx);
            g_gtd.detailIdx = -1;
            break;
        case GtdConfirm::Tasks: gtd_delete_selected(); break;
        case GtdConfirm::Project:
            if(g_gtd.projectDrill >= 0 && g_gtd.projectDrill < (int)g_gtd.projectList.size()) {
                std::string name = g_gtd.projectList[g_gtd.projectDrill];
                auto &projs = g_gtd.data["projects"];
                for(int i = (int)projs.size() - 1; i >= 0; --i)
                    if(projs[i].asString() == name) projs.elements.erase(projs.elements.begin() + i);
                auto &tasks = g_gtd.data["tasks"];
                for(int i = 0; i < (int)tasks.size(); ++i)
                    if(tasks[i]["project"].asString() == name) tasks[i].set("project", "");
                g_gtd.projectDrill = -1;
            }
            break;
        case GtdConfirm::Context:
            if(!g_gtd.renameTarget.empty()) {
                auto &arr = g_gtd.data["contexts"];
                for(int i = (int)arr.size() - 1; i >= 0; --i)
                    if(arr[i].asString() == g_gtd.renameTarget) arr.elements.erase(arr.elements.begin() + i);
                auto &tasks = g_gtd.data["tasks"];
                for(int i = 0; i < (int)tasks.size(); ++i)
                    if(tasks[i]["context"].asString() == g_gtd.renameTarget) tasks[i].set("context", "");
            }
            break;
        case GtdConfirm::Tag:
            if(!g_gtd.renameTarget.empty()) {
                auto &arr = g_gtd.data["tags"];
                for(int i = (int)arr.size() - 1; i >= 0; --i)
                    if(arr[i].asString() == g_gtd.renameTarget) arr.elements.erase(arr.elements.begin() + i);
                auto &tasks = g_gtd.data["tasks"];
                for(int i = 0; i < (int)tasks.size(); ++i) {
                    auto &tt = tasks[i]["tags"];
                    if(!tt.isArray()) continue;
                    JsonValue kept = JsonValue::array();
                    for(int j = 0; j < (int)tt.size(); ++j)
                        if(tt[j].asString() != g_gtd.renameTarget) kept.pushBack(tt[j]);
                    tasks[i].set("tags", kept);
                }
            }
            break;
        case GtdConfirm::ArchiveMonth:
            if(g_gtd.archiveSel >= 0 && g_gtd.archiveSel < (int)g_gtd.archiveMonths.size()) {
                std::string path = gtd_archive_dir() + "/" + g_gtd.archiveMonths[g_gtd.archiveSel] + ".json";
                remove(path.c_str());
                g_gtd.archiveMonths.erase(g_gtd.archiveMonths.begin() + g_gtd.archiveSel);
                if(g_gtd.archiveSel >= (int)g_gtd.archiveMonths.size())
                    g_gtd.archiveSel = (int)g_gtd.archiveMonths.size() - 1;
                if(g_gtd.archiveSel < 0) g_gtd.archiveSel = 0;
            }
            break;
        default: break;
    }
    g_gtd.confirm = GtdConfirm::None;
    gtd_save();
    gtd_rebuild();
}

static void gtd_open_detail() {
    if(g_gtd.sel < 0 || g_gtd.sel >= (int)g_gtd.filtered.size()) return;
    g_gtd.detailIdx = g_gtd.filtered[g_gtd.sel];
    g_gtd.detailField = 0;
    g_gtd.detailScroll = 0;
    g_gtd.mode = GtdMode::Detail;
}

static void gtd_begin_confirm(const std::string &title, const std::string &action, GtdConfirm kind,
                              GtdMode ret = GtdMode::List) {
    g_gtd.confirmTitle = title;
    g_gtd.confirmAction = action;
    g_gtd.confirm = kind;
    g_gtd.confirmReturn = ret;
    g_gtd.mode = GtdMode::Confirm;
}

static void gtd_cycle_view(int dir) {
    g_gtd.view = (g_gtd.view + dir + 5) % 5;
    g_gtd.sel = 0;
    g_gtd.scroll = 0;
    g_gtd.projectDrill = -1;
    g_gtd.folded.clear();
    g_gtd.multiSel.clear();
    g_gtd.multiAnchor = -1;
    gtd_rebuild();
}

// ===========================================================================
// 输入法候选条
// ===========================================================================
// 只在 GTD 的文本输入行上用:走 fcitx5+rime 那条 D-Bus 后端,词库和匹配都在 fcitx5
// 那头,这边只当客户端。没有输入法时(没连上 fcitx5)后端恒返回「没消费」,键盘直出。

static const lv_font_t *ime_font() {
    if(g_ime_font) return g_ime_font;
    if(g_ui_font) return g_ui_font;
    return LV_FONT_DEFAULT;
}

// 候选条按像素宽度分页要好 IME 自己知道每个候选用当前字体占多宽
static int ime_measure_width(const char *text) {
    if(!text) return 0;
    return (int)lv_text_get_width(text, (uint32_t)strlen(text), ime_font(), 0);
}

// 横排一页固定 5 个候选,和 fcitx5+rime 的策略一致(rime 的 menu/page_size)
static constexpr int kImeCandPerPage = 5;
static constexpr int kImePad = 4;      // 框内边距,和 create_ime_bar 的 pad_all 一致
static constexpr int kImeRuleGap = 2;  // 分隔线上下各留的空隙
static constexpr int kImeRuleH = 1;

// 候选条行高跟着输入法字号走,字号调大也不会切掉下半截
static int ime_line_h() {
    int lh = lv_font_get_line_height(ime_font());
    return lh < 12 ? 12 : lh;
}

static int ime_bar_h(int cand_h = 0) {
    if(cand_h <= 0) cand_h = ime_line_h();
    return kImePad * 2 + ime_line_h() + kImeRuleGap * 2 + kImeRuleH + cand_h;
}

static lv_obj_t *g_ime_bar = nullptr;    // 候选框本体(容器)
static lv_obj_t *g_ime_head = nullptr;   // 编码行
static lv_obj_t *g_ime_rule = nullptr;   // 编码行与候选行之间的分隔线
static lv_obj_t *g_ime_cands = nullptr;  // 候选行

// 候选条布局时顺手记下每个候选占的那一段像素,点击选字按它查表。存的是相对
// g_ime_cands 内容区的偏移,框挪到哪都跟着走。
struct ImeCandSpan { int lo; int hi; int idx; };
static std::vector<ImeCandSpan> g_ime_cand_spans;

// 候选框是「编码一行、分隔线、候选一行」三块拼的,这里造齐三块,后面只改尺寸和文本。
static void create_ime_bar() {
    if(g_ime_bar) return;
    int h = ime_bar_h();
    g_ime_bar = box_raw(g_root, 8, chrome_bottom() - h, 120, h);
    lv_obj_set_style_pad_all(g_ime_bar, kImePad, 0);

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

// 三块的摆放:编码行贴顶、分隔线接着、候选块占下面 cand_h 像素。坐标相对框的内容区。
static void ime_bar_place(int content_w, int cand_h, int cand_line_space) {
    int lh = ime_line_h();
    lv_obj_set_pos(g_ime_head, 0, 0);
    lv_obj_set_size(g_ime_head, content_w, lh);
    int ry = lh + kImeRuleGap;
    lv_obj_set_pos(g_ime_rule, 0, ry);
    lv_obj_set_size(g_ime_rule, content_w, kImeRuleH);
    lv_obj_set_style_text_line_space(g_ime_cands, cand_line_space, 0);
    lv_obj_set_pos(g_ime_cands, 0, ry + kImeRuleH + kImeRuleGap);
    lv_obj_set_size(g_ime_cands, content_w, cand_h);
}

// 横排候选框:上行编码、中间分隔线、下行候选。分页固定 5 个交给后端,框宽按两行里
// 宽的那行收缩,再把 x 往左挪到整个框落在屏内,候选不会被框边裁掉。
static void ime_bar_layout_horizontal(int x, int y, int max_w) {
    const lv_font_t *f = ime_font();
    TypixIme &ime = typix_ime();
    ime.set_display_width(0);            // 0 = 让后端把整页候选都交出来
    ime.set_page_size(kImeCandPerPage);

    std::string head = ime.composition();
    const auto &c = ime.candidates();
    int hi = ime.highlight_index();
    std::string s;
    g_ime_cand_spans.clear();
    int span_x = 0;
    int space_w = f ? (int)lv_text_get_width(" ", 1, f, 0) : 0;
    for(size_t i = 0; i < c.size(); ++i) {
        std::string part = std::to_string((int)i + 1) + "." + c[i];
        if((int)i == hi) part = "[" + part + "]";
        if(!s.empty()) s += " ";
        s += part;
        int pw = f ? (int)lv_text_get_width(part.c_str(), (uint32_t)part.size(), f, 0) : 0;
        // 尾端带上后面那个空格:两个候选之间点下去算左边那个,不然窄字之间全是死区
        g_ime_cand_spans.push_back({span_x, span_x + pw + space_w, (int)i});
        span_x += pw + space_w;
    }

    int head_w = f ? (int)lv_text_get_width(head.c_str(), (uint32_t)head.size(), f, 0) : 0;
    int cand_w = f ? (int)lv_text_get_width(s.c_str(), (uint32_t)s.size(), f, 0) : 0;
    int box_w = (head_w > cand_w ? head_w : cand_w) + kImePad * 2 + 2;  // 2 = 左右边框
    if(box_w < 120) box_w = 120;
    if(box_w > max_w) box_w = max_w;
    if(box_w < 120) box_w = 120;
    if(x + box_w > screen_w() - 8) x = screen_w() - 8 - box_w;
    if(x < 8) x = 8;

    lv_label_set_text(g_ime_head, head.c_str());
    lv_label_set_text(g_ime_cands, s.c_str());
    ime_bar_place(box_w - kImePad * 2 - 2, ime_line_h(), 0);
    lv_obj_set_pos(g_ime_bar, x, y);
    lv_obj_set_size(g_ime_bar, box_w, ime_bar_h());
}

// LVGL 的 textarea 把「把光标滚进可视区」整个做成了 LV_ANIM_ON,要一百多毫秒才走完。
// 而候选条的位置是紧接着按键处理算的,这时读到的 label 坐标还是滚动之前的 —— 框会挑
// 错边、还会咬进光标行。这里照 LVGL 那两条纵向判断把滚动一次性钉到终点。
static void textarea_snap_cursor_scroll(lv_obj_t *ta) {
    lv_obj_t *label = lv_textarea_get_label(ta);
    if(!label) return;
    lv_point_t p {};
    lv_label_get_letter_pos(label, lv_textarea_get_cursor_pos(ta), &p);
    const lv_font_t *f = lv_obj_get_style_text_font(ta, LV_PART_MAIN);
    int fh = f ? lv_font_get_line_height(f) : 0;
    int content_h = (int)lv_obj_get_content_height(ta);
    if(p.y < (int)lv_obj_get_scroll_top(ta)) {
        lv_obj_scroll_to_y(ta, p.y, LV_ANIM_OFF);
    }
    if(p.y + fh - (int)lv_obj_get_scroll_top(ta) > content_h) {
        lv_obj_scroll_to_y(ta, p.y - content_h + fh, LV_ANIM_OFF);
    }
}

static void update_ime_bar() {
    create_ime_bar();
    if(!g_ime_bar) return;
    TypixIme &ime = typix_ime();
    if(!ime.active() || !ime.composing()) {
        lv_obj_add_flag(g_ime_bar, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_clear_flag(g_ime_bar, LV_OBJ_FLAG_HIDDEN);

    // 候选条按光标那一行摆放:放得下就让框顶对齐下一行的行顶,放不下就整条翻上去。
    int x = 12;
    int y = 500;
    int line_top = -1;
    int line_pitch = 0;
    lv_obj_t *ta = g_gtd.input;
    if(ta) {
        textarea_snap_cursor_scroll(ta);
        lv_obj_t *ta_label = lv_textarea_get_label(ta);
        if(ta_label) {
            // 必须用 lv_obj_get_coords() 的**绝对**坐标,不能用 lv_obj_get_y():后者会把
            // 父对象的滚动量加回去,量出来的是「文档坐标」,正文一滚就算到屏幕外去了。
            lv_area_t ta_area {}, la_area {};
            lv_obj_get_coords(ta, &ta_area);
            lv_obj_get_coords(ta_label, &la_area);
            lv_point_t p {};
            lv_label_get_letter_pos(ta_label, lv_textarea_get_cursor_pos(ta), &p);
            x = la_area.x1 + p.x;
            line_top = la_area.y1 + p.y;
            const lv_font_t *af = g_ui_font ? g_ui_font : LV_FONT_DEFAULT;
            int fh = af ? lv_font_get_line_height(af) : g_settings.ui_font_size();
            line_pitch = fh + (int)lv_obj_get_style_text_line_space(ta, 0);
        }
    }
    if(x < 8) x = 8;
    if(x > 360) x = 360;

    const int bh = ime_bar_h();
    const int cb = chrome_bottom();
    if(line_top >= 0 && line_pitch > 0) {
        int below = line_top + line_pitch;
        if(below + bh <= cb) {
            y = below;
        } else {
            y = line_top - bh;
            if(y < 8) y = 8;
        }
    } else {
        if(y + bh > cb) y = cb - bh;
        if(y < 8) y = 8;
    }

    ime_bar_layout_horizontal(x, y, screen_w() - 16);
    lv_obj_move_foreground(g_ime_bar);
}

// ===========================================================================
// 渲染
// ===========================================================================

static void clear_root() {
    lv_obj_clean(g_root);
    g_status = nullptr;
    g_status_right = nullptr;
    g_gtd.input = nullptr;
    g_ime_bar = nullptr;
    g_ime_head = nullptr;
    g_ime_rule = nullptr;
    g_ime_cands = nullptr;
    // 背光浮层由 render() 按 g_bl_osd_until 补画,这里只丢指针,状态留着。
    g_bl_osd = nullptr;
    g_bl_osd_fill = nullptr;
    g_bl_osd_pct = nullptr;
    base_style(g_root);
}

static bool gtd_task_selected(int taskIdx) {
    if(g_gtd.multiSel.empty()) return false;
    return g_gtd.multiSel.count(g_gtd.data["tasks"][taskIdx]["id"].asString()) > 0;
}

static bool gtd_has_children(int treePos) {
    return treePos + 1 < (int)g_gtd.treeDepth.size() &&
           g_gtd.treeDepth[treePos + 1] > g_gtd.treeDepth[treePos];
}

// 树行前缀:与 ESP32 版同一套画法(│ ├─ └─ + 折叠三角 + 根节点标记)。
// 字形替换:▸/▾/◆ 在 Go-LavaPropo-NF-R 里没有字形,换成 ► / ▼ / ●。
static std::string gtd_tree_prefix(int pos) {
    auto &d = g_gtd.treeDepth;
    int n = (int)d.size();
    if(pos < 0 || pos >= n) return std::string();
    int depth = d[pos];
    bool hasChildren = (pos + 1 < n && d[pos + 1] > depth);
    bool isFolded = g_gtd.folded.count(pos) > 0;
    bool isLast = !(pos + 1 < n && d[pos + 1] <= depth);
    std::string prefix;
    for(int level = 0; level < depth; ++level) {
        // 前序排列里,pos 之前最近的同深度节点就是这一层的祖先
        int anc = -1;
        for(int q = pos - 1; q >= 0; --q)
            if(d[q] == level) { anc = q; break; }
        bool ancLast = anc < 0 || !(anc + 1 < n && d[anc + 1] <= level);
        prefix += ancLast ? "  " : "│ ";
    }
    if(hasChildren) prefix += isFolded ? "► " : "▼ ";
    else if(depth > 0) prefix += isLast ? "└─ " : "├─ ";
    else prefix += "● ";
    return prefix;
}

static std::string gtd_row_text(int taskIdx, int depth, int treePos, bool drilled) {
    auto &task = g_gtd.data["tasks"][taskIdx];
    std::string row;
    if(gtd_task_selected(taskIdx)) {
        row += "[*] ";
    } else if(drilled) {
        row += gtd_tree_prefix(treePos);
    } else {
        row = std::string((size_t)(depth > 6 ? 6 : depth) * 2, ' ');
    }
    row += gtd_status_mark(task["status"].asString("todo"));
    row += " ";
    std::string pri = task["priority"].asString("B");
    if(!pri.empty()) row += pri + " ";
    row += task["title"].asString();
    std::string project = task["project"].asString();
    if(!project.empty()) row += "  @" + project;
    std::string ctx = task["context"].asString();
    if(!ctx.empty()) row += "  @" + ctx;
    auto &tags = task["tags"];
    if(tags.isArray())
        for(int i = 0; i < (int)tags.size(); ++i) row += " #" + tags[i].asString();
    std::string due = task["due"].asString();
    if(!due.empty()) row += "  截止 " + due;
    int prog = task["progress"].asInt(0);
    if(prog > 0) row += "  " + std::string(progress_icon(prog)) + " " + std::to_string(prog) + "%";
    return row;
}

// 行数一律按屏高实算,不按模式分别传下限 —— 界面字号调大后硬画固定行数会溢出屏外。
static int gtd_visible_rows() {
    return visible_rows_from(58, 50);
}

static void gtd_center_panel(int w, int h, int &x, int &y) {
    x = (screen_w() - w) / 2;
    y = (chrome_bottom() - h) / 2;
    if(y < ui_px(8)) y = ui_px(8);
}

static lv_obj_t *gtd_dialog(const std::string &title, int w, int h) {
    int x = 0, y = 0;
    gtd_center_panel(w, h, x, y);
    lv_obj_t *dlg = box_raw(g_root, x, y, w, h, false);
    lv_obj_set_style_bg_color(dlg, g_theme.bg, 0);
    lv_obj_set_style_border_width(dlg, 2, 0);
    lv_obj_t *t = label_raw(dlg, title, ui_px(8), ui_px(10), w - ui_px(16), ui_px(32));
    lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_move_foreground(dlg);
    return dlg;
}

// 底部文本输入行 + 输入法候选条
static void gtd_text_input(int y0, int h0, const std::string &hint, const std::string &initial,
                           bool multiline = false) {
    // 这个输入行是按基准字号定的绝对位置(470/48 之类),字号拉大后会掉到屏外;
    // 候选条上方那块可用高度就是它的天花板,按它夹一下。
    int y = ui_px(y0);
    int lim = chrome_bottom() - ime_bar_h() - ui_px(6);
    int h = ui_px(h0);
    if(y + h > lim) h = lim - y;
    if(h < ui_px(30)) h = ui_px(30);
    if(y + h > lim) y = lim - h;
    if(y < ui_px(8)) y = ui_px(8);
    g_gtd.input = lv_textarea_create(g_root);
    lv_obj_set_pos(g_gtd.input, 8, y);
    lv_obj_set_size(g_gtd.input, screen_w() - 16, h);
    base_style(g_gtd.input);
    if(!multiline) lv_textarea_set_one_line(g_gtd.input, true);
    if(!hint.empty()) lv_textarea_set_placeholder_text(g_gtd.input, hint.c_str());
    if(!initial.empty()) lv_textarea_set_text(g_gtd.input, initial.c_str());
    lv_obj_add_state(g_gtd.input, LV_STATE_FOCUSED);
    lv_group_focus_obj(g_gtd.input);
    create_ime_bar();
    lv_obj_move_foreground(g_ime_bar);
    update_ime_bar();
}

// 文本输入模式的公共按键处理。返回 true 表示已消费。
static bool gtd_input_key(int key) {
    if(!g_gtd.input) return false;
    // 控制台这条通路把回车送成 '\r'(raw 模式关掉了 ICRNL),而 fcitx5 后端的键表里
    // 只有 '\n' 是 Return:不归一化的话 13 会落进「Ctrl+字母」那一支,组字时回车被当成
    // Ctrl+M,rime 不理,于是掉到下面「回车=提交」上去了。pjournal 是 linux_ime.cpp
    // 那层做的归一化,GTD 直接用 typix_ime(),得自己来。
    if(key == '\r') key = '\n';
    TypixIme &ime = typix_ime();
    if(key == KEY_IME_TOGGLE) {
        ime.toggle();
        update_ime_bar();
        return true;
    }
    std::string ime_out;
    if(ime.handle_key(key, ime_out)) {
        if(!ime_out.empty()) lv_textarea_add_text(g_gtd.input, ime_out.c_str());
        update_ime_bar();
        return true;
    }
    bool multiline = g_gtd.mode == GtdMode::Note;
    if(key == KEY_LEFT) { lv_textarea_cursor_left(g_gtd.input); return true; }
    if(key == KEY_RIGHT) { lv_textarea_cursor_right(g_gtd.input); return true; }
    if(key == KEY_UP) { if(multiline) lv_textarea_cursor_up(g_gtd.input); return true; }
    if(key == KEY_DOWN) { if(multiline) lv_textarea_cursor_down(g_gtd.input); return true; }
    if(key == KEY_HOME) { lv_textarea_set_cursor_pos(g_gtd.input, 0); return true; }
    if(key == KEY_END) { lv_textarea_set_cursor_pos(g_gtd.input, LV_TEXTAREA_CURSOR_LAST); return true; }
    if(key == 8) { lv_textarea_delete_char(g_gtd.input); return true; }
    if(key == 127) { lv_textarea_delete_char_forward(g_gtd.input); return true; }
    if(key == '\n' || key == '\r') {
        if(multiline) { lv_textarea_add_char(g_gtd.input, '\n'); return true; }
        return false;
    }
    if(key >= 32 && key < 127) {
        lv_textarea_add_char(g_gtd.input, (uint32_t)key);
        return true;
    }
    return false;
}

static void render_gtd_tabs() {
    for(int i = 0; i < 5; ++i) {
        lv_obj_t *tab = box(g_root, 8 + i * 202, 8, 196, 38, i == g_gtd.view);
        tap_on(tab, [i](int, int) { handle_key('1' + i); });
        lv_obj_set_style_border_width(tab, 0, 0);
        lv_obj_set_style_pad_all(tab, 0, 0);
        lv_obj_t *t = label(tab, std::string(i == g_gtd.view ? "● " : "") + k_gtd_views[i], 4, 6, 184, 26);
        lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
        if(i == g_gtd.view) lv_obj_set_style_text_color(t, g_theme.bg, 0);
    }
}

static void render_gtd_project_list() {
    // 和别的标签页一样顶着 tab 栏,项目列表就画在同一个列表区里(ESP32 的 drawList 也是
    // 先 drawTabBar 再按 view 分派)。以前这里改用一行「项目」标题,切过来像换了张界面。
    render_gtd_tabs();
    if(g_gtd.projectList.empty()) {
        lv_obj_t *empty = label_raw(g_root, "暂无项目。按 n 新建。", 0, screen_h() / 2 - 20, screen_w(), 40);
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
        return;
    }
    if(g_gtd.sel >= (int)g_gtd.projectList.size()) g_gtd.sel = (int)g_gtd.projectList.size() - 1;
    if(g_gtd.sel < 0) g_gtd.sel = 0;
    int visible = gtd_visible_rows();
    if(g_gtd.sel < g_gtd.scroll) g_gtd.scroll = g_gtd.sel;
    if(g_gtd.sel >= g_gtd.scroll + visible) g_gtd.scroll = g_gtd.sel - visible + 1;
    if(g_gtd.scroll < 0) g_gtd.scroll = 0;
    auto &tasks = g_gtd.data["tasks"];
    for(int i = 0; i < visible && g_gtd.scroll + i < (int)g_gtd.projectList.size(); ++i) {
        int idx = g_gtd.scroll + i;
        const std::string &name = g_gtd.projectList[idx];
        int total = 0, done = 0;
        for(int t = 0; t < (int)tasks.size(); ++t) {
            if(tasks[t]["project"].asString() != name) continue;
            total++;
            if(tasks[t]["status"].asString("todo") == "done") done++;
        }
        std::string row = "● " + name + "   " + std::to_string(done) + "/" + std::to_string(total);
        lv_obj_t *r = box(g_root, 8, 58 + i * 50, screen_w() - 16, 46, idx == g_gtd.sel);
        tap_on(r, [idx](int, int) { g_gtd.sel = idx; handle_key('\n'); });
        lv_obj_t *l = label(r, row, 6, 7, screen_w() - 36, 30);
        lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
        if(idx == g_gtd.sel) lv_obj_set_style_text_color(l, g_theme.bg, 0);
    }
}

// 选项目用的就是「项目」标签页那张列表:同一个标题、同一套行几何、同一套「done/total」
// 文案,末尾多一行「(无)」用来清空归属。区别只在语义:这里 ↑↓ 挪的是 pickerSel,
// Enter 是把该项目记到当前任务上,而不是进这个项目。
static void render_gtd_project_picker() {
    label(g_root, "项目", 8, 8, screen_w() - 16, 32);
    auto &tasks = g_gtd.data["tasks"];
    int n = (int)g_gtd.pickerOpts.size();
    if(n == 0) return;
    if(g_gtd.pickerSel >= n) g_gtd.pickerSel = n - 1;
    if(g_gtd.pickerSel < 0) g_gtd.pickerSel = 0;
    int visible = gtd_visible_rows();
    if(g_gtd.pickerSel < g_gtd.pickerScroll) g_gtd.pickerScroll = g_gtd.pickerSel;
    if(g_gtd.pickerSel >= g_gtd.pickerScroll + visible) g_gtd.pickerScroll = g_gtd.pickerSel - visible + 1;
    if(g_gtd.pickerScroll < 0) g_gtd.pickerScroll = 0;

    for(int i = 0; i < visible && g_gtd.pickerScroll + i < n; ++i) {
        int idx = g_gtd.pickerScroll + i;
        const std::string &name = g_gtd.pickerOpts[idx].first;
        int total = 0, done = 0;
        for(int t = 0; t < (int)tasks.size(); ++t) {
            if(tasks[t]["project"].asString() != name) continue;
            total++;
            if(tasks[t]["status"].asString("todo") == "done") done++;
        }
        std::string row = "● " + (name.empty() ? std::string("(无)") : name) + "   " +
                          std::to_string(done) + "/" + std::to_string(total);
        bool on = idx == g_gtd.pickerSel;
        lv_obj_t *r = box(g_root, 8, 58 + i * 50, screen_w() - 16, 46, on);
        tap_on(r, [idx](int, int) { g_gtd.pickerSel = idx; handle_key('\n'); });
        lv_obj_t *l = label(r, row, 6, 7, screen_w() - 36, 30);
        lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
        if(on) lv_obj_set_style_text_color(l, g_theme.bg, 0);
    }
}

static void render_gtd_list() {
    render_gtd_tabs();
    int visible = gtd_visible_rows();
    if(g_gtd.sel < g_gtd.scroll) g_gtd.scroll = g_gtd.sel;
    if(g_gtd.sel >= g_gtd.scroll + visible) g_gtd.scroll = g_gtd.sel - visible + 1;
    if(g_gtd.scroll < 0) g_gtd.scroll = 0;
    bool drilled = gtd_in_project_drill();
    if(g_gtd.filtered.empty()) {
        lv_obj_t *empty = label_raw(g_root, "暂无任务。按 a 添加。", 0, screen_h() / 2 - 20, screen_w(), 40);
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
    }
    for(int i = 0; i < visible && g_gtd.scroll + i < (int)g_gtd.filtered.size(); ++i) {
        int display_idx = g_gtd.scroll + i;
        int task_idx = g_gtd.filtered[display_idx];
        int depth = display_idx < (int)g_gtd.depth.size() ? g_gtd.depth[display_idx] : 0;
        int treePos = display_idx < (int)g_gtd.visPos.size() ? g_gtd.visPos[display_idx] : 0;
        std::string row = gtd_row_text(task_idx, depth, treePos, drilled);
        lv_obj_t *r = box(g_root, 8, 58 + i * 50, screen_w() - 16, 46, display_idx == g_gtd.sel);
        tap_on(r, [display_idx](int, int) { g_gtd.sel = display_idx; handle_key('\n'); });
        lv_obj_t *l = label(r, row, 6, 7, screen_w() - 36, 30);
        lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
        if(display_idx == g_gtd.sel) lv_obj_set_style_text_color(l, g_theme.bg, 0);
    }
}

static void render_gtd_detail() {
    auto &tasks = g_gtd.data["tasks"];
    if(g_gtd.detailIdx < 0 || g_gtd.detailIdx >= (int)tasks.size()) {
        g_gtd.mode = GtdMode::List;
        render_gtd_list();
        return;
    }
    auto &task = tasks[g_gtd.detailIdx];
    std::string head = std::string(gtd_status_mark(task["status"].asString("todo"))) + " " +
                       task["priority"].asString("B") + "  " + task["title"].asString();
    label(g_root, "详情  " + head, 8, 6, screen_w() - 16, 34);
    // 9 个字段都是按 ui_px 往下排的,字号一大就装不下(42 号那档 备注 整行在屏外、
    // 进度 被切掉一半),而光标还能走到这些行上。跟列表页一个办法:光标挪到哪就滚到哪,
    // 行号减掉 detailScroll 才是它在屏幕上的位置。
    int rows = visible_rows_from(50, 54);
    if(g_gtd.detailField < g_gtd.detailScroll) g_gtd.detailScroll = g_gtd.detailField;
    if(g_gtd.detailField >= g_gtd.detailScroll + rows)
        g_gtd.detailScroll = g_gtd.detailField - rows + 1;
    if(g_gtd.detailScroll > k_gtd_field_count - rows) g_gtd.detailScroll = k_gtd_field_count - rows;
    if(g_gtd.detailScroll < 0) g_gtd.detailScroll = 0;
    for(int i = g_gtd.detailScroll; i < k_gtd_field_count && i < g_gtd.detailScroll + rows; ++i) {
        const GtdField &f = k_gtd_fields[i];
        std::string value;
        if(f.type == 'p') {
            std::string p = task["priority"].asString("B");
            value = p;
            for(int k = 0; k < 3; ++k)
                if(std::string(k_gtd_priority[k]) == p) value = k_gtd_priority_disp[k];
        } else if(f.type == 't') {
            std::string s = task["status"].asString("todo");
            value = s;
            for(int k = 0; k < 4; ++k)
                if(std::string(k_gtd_status[k]) == s) value = k_gtd_status_disp[k];
        } else if(f.type == 'c') {
            std::string c = task["context"].asString();
            value = c.empty() ? "(无)" : "@" + c;
        } else if(f.type == 'g') {
            auto &tt = task["tags"];
            if(tt.isArray())
                for(int j = 0; j < (int)tt.size(); ++j)
                    value += (value.empty() ? "" : " ") + std::string("#") + tt[j].asString();
            if(value.empty()) value = "(无)";
        } else if(f.type == 'n') {
            int pct = task["progress"].asInt(0);
            value = std::string(progress_icon(pct)) + " " + std::to_string(pct) + "%";
        } else if(f.type == 'm') {
            std::string note = task["note"].asString();
            size_t nl = note.find('\n');
            value = nl == std::string::npos ? note : note.substr(0, nl) + " …";
            if(value.empty()) value = "(空)";
        } else {
            value = task[f.key].asString();
            if(value.empty()) value = "(无)";
        }
        lv_obj_t *r = box(g_root, 8, 50 + (i - g_gtd.detailScroll) * 54, screen_w() - 16, 50,
                          i == g_gtd.detailField);
        tap_on(r, [i](int, int) { g_gtd.detailField = i; handle_key('\n'); });
        lv_obj_t *a = label(r, f.label, 6, 9, 180, 30);
        lv_obj_t *b = label(r, value, 196, 9, screen_w() - 216, 30);
        lv_label_set_long_mode(b, LV_LABEL_LONG_CLIP);
        if(i == g_gtd.detailField) {
            lv_obj_set_style_text_color(a, g_theme.bg, 0);
            lv_obj_set_style_text_color(b, g_theme.bg, 0);
        }
    }
}

static void render_gtd_picker() {
    int n = (int)g_gtd.pickerOpts.size();
    // 行距、框高、标题下面从哪儿开始,全都过 ui_px —— 这几个数以前是画死的(42/38/48),
    // 界面字号一拉大,文字比选项框还高,底下被切掉一截。列表页的行就是这么缩放的,
    // 弹框这里当初漏了。框高跟着字号走之后,也不用再靠缩字体去将就了。
    int row_h = ui_px(42);
    int top = ui_px(48);
    int box_h = ui_px(38);
    int text_y = ui_px(5);
    int text_h = ui_px(30);
    int cap = chrome_bottom() - ui_px(16);  // 别顶到状态栏
    int h = std::min(cap, ui_px(70) + n * row_h);
    int w = 520;
    lv_obj_t *dlg = gtd_dialog(k_gtd_fields[g_gtd.pickerField].label, w, h);
    int visible = (h - top) / row_h;
    if(visible < 1) visible = 1;
    if(g_gtd.pickerSel < g_gtd.pickerScroll) g_gtd.pickerScroll = g_gtd.pickerSel;
    if(g_gtd.pickerSel >= g_gtd.pickerScroll + visible) g_gtd.pickerScroll = g_gtd.pickerSel - visible + 1;
    if(g_gtd.pickerScroll < 0) g_gtd.pickerScroll = 0;
    for(int i = 0; i < visible && g_gtd.pickerScroll + i < n; ++i) {
        int idx = g_gtd.pickerScroll + i;
        bool on = idx == g_gtd.pickerSel;
        bool ticked = g_gtd.pickerToggled.count(idx) > 0;
        lv_obj_t *r = box_raw(dlg, 8, top + i * row_h, w - 32, box_h, on);
        tap_on(r, [idx](int, int) { g_gtd.pickerSel = idx; handle_key('\n'); });
        std::string text = g_gtd.pickerOpts[idx].second;
        if(k_gtd_fields[g_gtd.pickerField].type == 'g') text = std::string(ticked ? "[x] " : "[ ] ") + text;
        lv_obj_t *l = label_raw(r, text, 6, text_y, w - 52, text_h);
        lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
        if(on) lv_obj_set_style_text_color(l, g_theme.bg, 0);
    }
}

static int gtd_days_in_month(int year, int month) {
    static const int d[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if(month < 1 || month > 12) return 30;
    if(month == 2 && ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0)) return 29;
    return d[month - 1];
}

static int gtd_weekday(int year, int month, int day) {
    tm t {};
    t.tm_year = year - 1900;
    t.tm_mon = month - 1;
    t.tm_mday = day;
    t.tm_hour = 12;
    mktime(&t);
    return t.tm_wday;
}

static void render_gtd_calendar() {
    int w = 620;
    // 星期行、第一排格子的位置、格子高、行距、底部提示,全过 ui_px —— 以前是画死的
    // (50/84/46/52/42),界面字号 42 时格子里塞不下字。
    int head_y = ui_px(50);
    int grid_y = ui_px(84);
    int pitch = ui_px(52);
    int cell_h = ui_px(46);
    // 底部那行提示在字号 42 下有 924px 宽,框里只有 588px,必然折成两行,按两行留高度
    int foot_h = ui_line_h() * 2 + ui_px(6);
    int cap = chrome_bottom() - ui_px(16);
    int h = grid_y + 6 * pitch + foot_h;
    if(h > cap) {  // 六排的月份(31 号从周六起)装不下屏:行距压到刚好
        h = cap;
        pitch = (h - foot_h - grid_y) / 6;
        cell_h = pitch - ui_px(4);
    }
    lv_obj_t *dlg = gtd_dialog(std::to_string(g_gtd.calYear) + "年" + std::to_string(g_gtd.calMonth) + "月", w, h);
    const char *wd[] = {"日", "一", "二", "三", "四", "五", "六"};
    for(int i = 0; i < 7; ++i) label_raw(dlg, wd[i], 16 + i * 84, head_y, 76, ui_px(26));
    int days = gtd_days_in_month(g_gtd.calYear, g_gtd.calMonth);
    int first = gtd_weekday(g_gtd.calYear, g_gtd.calMonth, 1);
    for(int d = 1; d <= days; ++d) {
        int cell = first + d - 1;
        int row = cell / 7, col = cell % 7;
        bool on = d == g_gtd.calSelDay;
        lv_obj_t *r = box_raw(dlg, 16 + col * 84, grid_y + row * pitch, 76, cell_h, on);
        tap_on(r, [d](int, int) { g_gtd.calSelDay = d; handle_key('\n'); });
        lv_obj_t *l = label_raw(r, std::to_string(d), 0, ui_px(8), 76, ui_px(28));
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        if(on) lv_obj_set_style_text_color(l, g_theme.bg, 0);
    }
    label_raw(dlg, "方向键选日期 h/l换月 Enter确定 c清除 Esc取消", 8, h - foot_h + ui_px(4),
              w - 32, foot_h - ui_px(6));
}

static void render_gtd_context_mgr(bool is_ctx) {
    const auto &list = is_ctx ? g_gtd.contextList : g_gtd.tagList;
    int &sel = is_ctx ? g_gtd.ctxSel : g_gtd.tagSel;
    std::string title = is_ctx ? "情境管理" : "标签管理";
    label(g_root, title + "  " + std::to_string(list.size()) + "项", 8, 8, screen_w() - 16, 32);
    if(list.empty()) {
        lv_obj_t *empty = label_raw(g_root, is_ctx ? "暂无情境。按 a 添加。" : "暂无标签。按 a 添加。",
                                    0, screen_h() / 2 - 20, screen_w(), 40);
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
        return;
    }
    if(sel >= (int)list.size()) sel = (int)list.size() - 1;
    if(sel < 0) sel = 0;
    int visible = gtd_visible_rows();
    if(sel < g_gtd.scroll) g_gtd.scroll = sel;
    if(sel >= g_gtd.scroll + visible) g_gtd.scroll = sel - visible + 1;
    if(g_gtd.scroll < 0) g_gtd.scroll = 0;
    auto &tasks = g_gtd.data["tasks"];
    for(int i = 0; i < visible && g_gtd.scroll + i < (int)list.size(); ++i) {
        int idx = g_gtd.scroll + i;
        int used = 0;
        for(int t = 0; t < (int)tasks.size(); ++t) {
            if(is_ctx) {
                if(tasks[t]["context"].asString() == list[idx]) used++;
            } else {
                auto &tt = tasks[t]["tags"];
                if(!tt.isArray()) continue;
                for(int j = 0; j < (int)tt.size(); ++j)
                    if(tt[j].asString() == list[idx]) { used++; break; }
            }
        }
        std::string row = (is_ctx ? "@" : "#") + list[idx] + "   " + std::to_string(used) + "项";
        lv_obj_t *r = box(g_root, 8, 58 + i * 50, screen_w() - 16, 46, idx == sel);
        // 管理界面里回车没有含义,点一下只把选中项挪过去,起码给个反馈
        tap_on(r, [is_ctx, idx](int, int) { (is_ctx ? g_gtd.ctxSel : g_gtd.tagSel) = idx; render(); });
        lv_obj_t *l = label(r, row, 6, 7, screen_w() - 36, 30);
        lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
        if(idx == sel) lv_obj_set_style_text_color(l, g_theme.bg, 0);
    }
}

// 全局统计那十二行的文案。render_gtd_summary 要先知道有几行才能把框高定出来,所以拆出来。
static std::vector<std::string> gtd_summary_global_lines() {
    auto &tasks = g_gtd.data["tasks"];
    int total = (int)tasks.size();
    int byStatus[4] = {0, 0, 0, 0};
    int byPri[3] = {0, 0, 0};
    int overdue = 0;
    std::string today = today_string();
    for(int i = 0; i < (int)tasks.size(); ++i) {
        auto &t = tasks[i];
        std::string s = t["status"].asString("todo");
        for(int k = 0; k < 4; ++k)
            if(s == k_gtd_status[k]) byStatus[k]++;
        std::string p = t["priority"].asString("B");
        for(int k = 0; k < 3; ++k)
            if(p == k_gtd_priority[k]) byPri[k]++;
        std::string due = t["due"].asString();
        if(!due.empty() && s != "done" && due < today) overdue++;
    }
    std::vector<std::string> lines = {
        "总计        " + std::to_string(total),
        "待办        " + std::to_string(byStatus[0]),
        "进行中      " + std::to_string(byStatus[1]),
        "已完成      " + std::to_string(byStatus[2]),
        "等待中      " + std::to_string(byStatus[3]),
        "",
        "优先级 A    " + std::to_string(byPri[0]),
        "优先级 B    " + std::to_string(byPri[1]),
        "优先级 C    " + std::to_string(byPri[2]),
        "",
        "已逾期      " + std::to_string(overdue),
        "项目数      " + std::to_string((int)g_gtd.projectList.size()),
    };
    return lines;
}

// 全局统计:s/S 里的 S
static void render_gtd_summary_global(lv_obj_t *dlg, int w, int top, int pitch) {
    auto lines = gtd_summary_global_lines();
    for(int i = 0; i < (int)lines.size(); ++i)
        label_raw(dlg, lines[i], ui_px(24), top + i * pitch, w - ui_px(48), ui_line_h() + 2);
}

// 按像素宽度折行。按 UTF-8 字符推进,不在多字节字符中间切断。
static size_t utf8_next(const std::string &s, size_t i) {
    if(i >= s.size()) return s.size();
    unsigned char c = (unsigned char)s[i];
    size_t n = 1;
    if((c & 0xE0) == 0xC0) n = 2;
    else if((c & 0xF0) == 0xE0) n = 3;
    else if((c & 0xF8) == 0xF0) n = 4;
    if(i + n > s.size()) n = 1;
    return i + n;
}

static std::vector<std::string> wrap_text_px(const std::string &text, int max_w,
                                             const lv_font_t *font) {
    std::vector<std::string> out;
    if(max_w <= 0 || !font) {
        out.push_back(text);
        return out;
    }
    // 先按显式换行切段,再逐段按宽度折
    std::vector<std::string> paras;
    std::string cur;
    for(char c : text) {
        if(c == '\n') { paras.push_back(cur); cur.clear(); }
        else cur.push_back(c);
    }
    paras.push_back(cur);
    for(const std::string &p : paras) {
        size_t pos = 0;
        while(pos < p.size()) {
            size_t end = pos;
            size_t lastBreak = std::string::npos;
            while(end < p.size()) {
                std::string sub = p.substr(pos, end - pos + 1);
                if(lv_text_get_width(sub.c_str(), (uint32_t)sub.size(), font, 0) > max_w) break;
                if(p[end] == ' ') lastBreak = end + 1;
                end = utf8_next(p, end);
                if(end > p.size()) end = p.size();
            }
            if(end >= p.size()) { out.push_back(p.substr(pos)); break; }
            if(lastBreak != std::string::npos && lastBreak > pos) {
                out.push_back(p.substr(pos, lastBreak - pos));
                pos = lastBreak;
                while(pos < p.size() && p[pos] == ' ') pos++;
            } else if(end > pos) {
                out.push_back(p.substr(pos, end - pos));
                pos = end;
            } else {
                out.push_back(p.substr(pos, utf8_next(p, pos) - pos));
                pos = utf8_next(p, pos);
            }
        }
    }
    return out;
}

// 单任务摘要:s/S 里的 s。情境 / 标签 / 进度 + 备注(按宽度折行,可滚动)。
// 与 ESP32 的 M_SUMMARY 对齐。
static void render_gtd_summary_task(lv_obj_t *dlg, int w, int h) {
    auto &tasks = g_gtd.data["tasks"];
    if(g_gtd.detailIdx < 0 || g_gtd.detailIdx >= (int)tasks.size()) return;
    auto &task = tasks[g_gtd.detailIdx];

    int pad = ui_px(8);
    int lh = ui_line_h();
    int y = ui_px(48);
    int content_w = w - pad * 2;

    std::string ctx = task["context"].asString();
    label_raw(dlg, "情境: " + (ctx.empty() ? std::string("(无)") : "@" + ctx), pad, y, content_w,
              lh + 2);
    y += lh;
    std::string tagStr;
    auto &tt = task["tags"];
    if(tt.isArray())
        for(int j = 0; j < (int)tt.size(); ++j)
            tagStr += (tagStr.empty() ? "" : " ") + std::string("#") + tt[j].asString();
    label_raw(dlg, "标签: " + (tagStr.empty() ? std::string("(无)") : tagStr), pad, y, content_w,
              lh + 2);
    y += lh;
    int pct = task["progress"].asInt(0);
    label_raw(dlg, "进度: " + std::string(progress_icon(pct)) + " " + std::to_string(pct) + "%", pad,
              y, content_w, lh + 2);
    y += lh + ui_px(6);

    // 分隔线
    lv_obj_t *sep = lv_obj_create(dlg);
    lv_obj_remove_style_all(sep);
    lv_obj_set_pos(sep, pad, y);
    lv_obj_set_size(sep, content_w, 1);
    lv_obj_set_style_bg_color(sep, g_theme.fg, 0);
    lv_obj_set_style_bg_opa(sep, LV_OPA_50, 0);
    y += ui_px(6);

    std::string note = task["note"].asString();
    if(note.empty()) {
        label_raw(dlg, "(无备注)", pad, y, content_w, lh + 2);
        return;
    }
    std::vector<std::string> lines = wrap_text_px(note, content_w, g_ui_font);
    int bottom = h - ui_px(8);
    int maxVis = (bottom - y) / lh;
    if(maxVis < 1) maxVis = 1;
    if(g_gtd.summaryScroll > (int)lines.size() - maxVis)
        g_gtd.summaryScroll = (int)lines.size() - maxVis;
    if(g_gtd.summaryScroll < 0) g_gtd.summaryScroll = 0;
    for(int i = 0; i < maxVis && g_gtd.summaryScroll + i < (int)lines.size(); ++i)
        label_raw(dlg, lines[g_gtd.summaryScroll + i], pad, y + i * lh, content_w, lh + 2);
}

static void render_gtd_summary() {
    if(!g_gtd.summaryGlobal) {
        // 单任务摘要的框要够高才放得下备注,但不越过 chrome_bottom
        int w = 560;
        int h = chrome_bottom() - ui_px(60);
        if(h < ui_px(200)) h = ui_px(200);
        lv_obj_t *dlg = gtd_dialog("任务摘要", w, h);
        render_gtd_summary_task(dlg, w, h);
        return;
    }
    // 十二行按字号排;排不下(字号 42 时刚好差一点)就把行距压到刚好,别溢出框外
    int w = 560;
    int top = ui_px(48);
    int pad = ui_px(8);
    int pitch = ui_line_h() + ui_px(4);
    int rows = (int)gtd_summary_global_lines().size();
    int cap = chrome_bottom() - ui_px(16);
    int h = top + rows * pitch + pad;
    if(h > cap) {
        h = cap;
        pitch = (h - top - pad) / rows;
    }
    lv_obj_t *dlg = gtd_dialog("任务摘要", w, h);
    render_gtd_summary_global(dlg, w, top, pitch);
}

static void render_gtd_archive() {
    if(g_gtd.archiveBrowsing) {
        label(g_root, "归档 " + g_gtd.archiveViewMonth + "  " +
                          std::to_string((int)g_gtd.archiveTasks.size()) + "项", 8, 8, screen_w() - 16, 32);
        int visible = visible_rows_from(58, 50);
        if(g_gtd.archiveViewSel >= (int)g_gtd.archiveTasks.size())
            g_gtd.archiveViewSel = (int)g_gtd.archiveTasks.size() - 1;
        if(g_gtd.archiveViewSel < 0) g_gtd.archiveViewSel = 0;
        int scroll = std::max(0, g_gtd.archiveViewSel - visible + 1);
        for(int i = 0; i < visible && scroll + i < (int)g_gtd.archiveTasks.size(); ++i) {
            auto &t = g_gtd.archiveTasks[scroll + i];
            std::string row = std::string(gtd_status_mark(t["status"].asString("done"))) + " " +
                              t["priority"].asString("B") + "  " + t["title"].asString();
            std::string completed = t["completed"].asString();
            if(!completed.empty()) row += "  " + completed;
            lv_obj_t *r = box(g_root, 8, 58 + i * 50, screen_w() - 16, 46, scroll + i == g_gtd.archiveViewSel);
            tap_on(r, [idx = scroll + i](int, int) { g_gtd.archiveViewSel = idx; render(); });
            lv_obj_t *l = label(r, row, 6, 7, screen_w() - 36, 30);
            lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
            if(scroll + i == g_gtd.archiveViewSel) lv_obj_set_style_text_color(l, g_theme.bg, 0);
        }
        return;
    }
    label(g_root, "归档管理  " + std::to_string((int)g_gtd.archiveMonths.size()) + "个月", 8, 8,
          screen_w() - 16, 32);
    if(g_gtd.archiveMonths.empty()) {
        lv_obj_t *empty = label_raw(g_root, "暂无归档。完成的任务会在次月自动归档。", 0,
                                    screen_h() / 2 - 20, screen_w(), 40);
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
        return;
    }
    if(g_gtd.archiveSel >= (int)g_gtd.archiveMonths.size()) g_gtd.archiveSel = (int)g_gtd.archiveMonths.size() - 1;
    if(g_gtd.archiveSel < 0) g_gtd.archiveSel = 0;
    int visible = visible_rows_from(58, 50);
    for(int i = 0; i < visible && i < (int)g_gtd.archiveMonths.size(); ++i) {
        std::string row = g_gtd.archiveMonths[i] + "   " +
                          std::to_string(i < (int)g_gtd.archiveCounts.size() ? g_gtd.archiveCounts[i] : 0) + "项";
        lv_obj_t *r = box(g_root, 8, 58 + i * 50, screen_w() - 16, 46, i == g_gtd.archiveSel);
        tap_on(r, [i](int, int) { g_gtd.archiveSel = i; handle_key('\n'); });
        lv_obj_t *l = label(r, row, 6, 7, screen_w() - 36, 30);
        lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
        if(i == g_gtd.archiveSel) lv_obj_set_style_text_color(l, g_theme.bg, 0);
    }
}

static void render_gtd_help() {
    // 条目长(最长那条「n 新建项目 r 重命名项目 d 删除项目」在字号 42 下有 861px),
    // 原来框只有 624 宽,字号一大就折成两行、第二行直接被切。屏宽 1024 本来就有富余,
    // 把框放宽到装得下最长那条,再把行高按字号缩放。
    int w = screen_w() - ui_px(40);
    int pad = ui_px(12);
    int lh = ui_line_h();
    int title_h = lh + 2;
    int top = pad + title_h + ui_px(8);
    int pitch = lh + ui_px(6);
    int inner_w = w - pad * 2 - 8;
    int cap = chrome_bottom() - ui_px(16);
    int n = (int)(sizeof(k_gtd_help) / sizeof(k_gtd_help[0]));
    int visible = (cap - top - ui_px(8)) / pitch;
    if(visible < 1) visible = 1;
    if(visible > n) visible = n;
    int h = top + visible * pitch + ui_px(8);
    if(h > cap) h = cap;
    lv_obj_t *dlg = box_raw(g_root, (screen_w() - w) / 2, (chrome_bottom() - h) / 2, w, h, false);
    lv_obj_set_style_bg_color(dlg, g_theme.bg, 0);
    lv_obj_set_style_border_width(dlg, 2, 0);
    lv_obj_move_foreground(dlg);
    label_raw(dlg, "GTD 快捷键", pad, pad, inner_w, title_h);
    if(g_gtd.helpScroll > n - visible) g_gtd.helpScroll = std::max(0, n - visible);
    if(g_gtd.helpScroll < 0) g_gtd.helpScroll = 0;
    for(int i = 0; i < visible && g_gtd.helpScroll + i < n; ++i)
        label_raw(dlg, k_gtd_help[g_gtd.helpScroll + i], ui_px(16), top + i * pitch, inner_w, lh + 2);
}

// 弹窗类模式下,先画好背后那一层界面
static void render_gtd_underlay(GtdMode prev) {
    switch(prev) {
        case GtdMode::Detail: render_gtd_detail(); break;
        case GtdMode::Archive: render_gtd_archive(); break;
        case GtdMode::ContextMgr:
        case GtdMode::TagMgr: render_gtd_context_mgr(prev == GtdMode::ContextMgr); break;
        case GtdMode::AddProject:
        case GtdMode::RenameProject: render_gtd_project_list(); break;
        default:
            if(gtd_project_list_page()) render_gtd_project_list();
            else render_gtd_list();
            break;
    }
}

static void render() {
    clear_root();
    gtd_rebuild();
    if(g_gtd.mode == GtdMode::Picker) {
        if(k_gtd_fields[g_gtd.pickerField].type == 'j') {
            // 项目:拿「项目」标签页那张列表来选,不另做一套居中弹框
            render_gtd_project_picker();
            status_left("GTD 项目  ↑↓选择 Enter记到任务上 Esc取消");
        } else {
            render_gtd_underlay(GtdMode::Detail);
            render_gtd_picker();
            status_left("GTD 选择  空格切换 Enter确定 Esc取消");
        }
        return;
    }
    if(g_gtd.mode == GtdMode::Calendar) {
        render_gtd_underlay(GtdMode::Detail);
        render_gtd_calendar();
        status_left("GTD 日期选择");
        return;
    }
    if(g_gtd.mode == GtdMode::Summary) {
        render_gtd_underlay(g_gtd.summaryPrev);
        render_gtd_summary();
        status_left("GTD 摘要  ↑↓滚动 Esc关闭");
        return;
    }
    if(g_gtd.mode == GtdMode::Help) {
        render_gtd_underlay(g_gtd.helpPrev);
        render_gtd_help();
        status_left("GTD 帮助  ↑↓滚动 Esc关闭");
        return;
    }
    if(g_gtd.mode == GtdMode::Detail || g_gtd.mode == GtdMode::Note) {
        render_gtd_detail();
        if(g_gtd.mode == GtdMode::Note) {
            std::string note = g_gtd.detailIdx >= 0 &&
                                       g_gtd.detailIdx < (int)g_gtd.data["tasks"].size()
                                   ? g_gtd.data["tasks"][g_gtd.detailIdx]["note"].asString()
                                   : "";
            gtd_text_input(48, 480, "备注内容,可多行", note, true);
            status_left(gtd_input_left_hint());
        } else {
            status_left("GTD 详情  ↑↓字段 Enter编辑 空格切换 Esc返回 ?帮助");
        }
        return;
    }
    if(g_gtd.mode == GtdMode::ContextMgr || g_gtd.mode == GtdMode::TagMgr) {
        render_gtd_context_mgr(g_gtd.mode == GtdMode::ContextMgr);
        status_left(g_gtd.mode == GtdMode::ContextMgr ? "GTD 情境  a添加 r重命名 d删除 Esc返回"
                                                      : "GTD 标签  a添加 r重命名 d删除 Esc返回");
        return;
    }
    if(g_gtd.mode == GtdMode::Archive) {
        render_gtd_archive();
        status_left(g_gtd.archiveBrowsing ? "GTD 归档浏览  ↑↓选择 Esc返回"
                                          : "GTD 归档  ↑↓选择 Enter浏览 d删除 Esc返回");
        return;
    }
    if(g_gtd.mode == GtdMode::Add || g_gtd.mode == GtdMode::AddProject ||
       g_gtd.mode == GtdMode::AddContext || g_gtd.mode == GtdMode::AddTag) {
        render_gtd_underlay(g_gtd.mode);
        std::string hint;
        if(g_gtd.mode == GtdMode::AddProject) hint = "新项目名称";
        else if(g_gtd.mode == GtdMode::AddContext) hint = "新情境名称(不含@)";
        else if(g_gtd.mode == GtdMode::AddTag) hint = "新标签名称(不含#)";
        else if(!g_gtd.pendingParent.empty()) hint = "子任务标题";
        else hint = "新任务标题";
        label(g_root, hint + (g_gtd.pendingProject.empty() ? "" : "  (@" + g_gtd.pendingProject + ")"),
              8, 440, screen_w() - 16, 26);
        gtd_text_input(470, 58, hint, "", false);
        status_left(gtd_input_left_hint());
        return;
    }
    if(g_gtd.mode == GtdMode::Filter) {
        render_gtd_underlay(GtdMode::List);
        std::string cur = g_gtd.filterText;
        if(!g_gtd.filterContext.empty()) cur += " @" + g_gtd.filterContext;
        for(auto &t : g_gtd.filterTags) cur += " #" + t;
        label(g_root, "筛选: " + (cur.empty() ? "(无)" : cur), 8, 440, screen_w() - 16, 26);
        gtd_text_input(470, 58, "关键词(匹配标题/备注),Enter确认", g_gtd.filterText, false);
        status_left(gtd_input_left_hint());
        return;
    }
    if(g_gtd.mode == GtdMode::Rename || g_gtd.mode == GtdMode::RenameProject ||
       g_gtd.mode == GtdMode::RenameContext || g_gtd.mode == GtdMode::RenameTag) {
        render_gtd_underlay(g_gtd.mode);
        label(g_root, "重命名: " + g_gtd.renameTarget, 8, 440, screen_w() - 16, 26);
        gtd_text_input(470, 58, "新名称", g_gtd.renameTarget, false);
        status_left(gtd_input_left_hint());
        return;
    }
    if(g_gtd.mode == GtdMode::Confirm) {
        render_gtd_underlay(g_gtd.confirmReturn);
        draw_confirm_overlay(g_gtd.confirmTitle, g_gtd.confirmAction);
        status_left("GTD 确认  Enter执行 Esc取消");
        return;
    }

    if(gtd_project_list_page()) {
        render_gtd_project_list();
        status_left("GTD 项目  " + std::to_string((int)g_gtd.projectList.size()) +
                    "个  Enter打开 n新建 r重命名 d删除 Esc返回");
        return;
    }
    render_gtd_list();
    if(!g_gtd.notice.empty()) {
        status_left(g_gtd.notice);
        g_gtd.notice.clear();
        return;
    }
    std::string left = std::string("GTD ") + k_gtd_views[g_gtd.view];
    if(gtd_in_project_drill()) left += " @" + g_gtd.projectList[g_gtd.projectDrill];
    left += "  " + std::to_string((int)g_gtd.filtered.size()) + "项";
    if(!g_gtd.multiSel.empty()) left += "  已选" + std::to_string((int)g_gtd.multiSel.size());
    if(!g_gtd.filterText.empty() || !g_gtd.filterContext.empty() || !g_gtd.filterTags.empty())
        left += "  [筛选中]";
    status_left(left);
}

// 回启动器只有一条规矩:退出前把写出去的东西真按进 eMMC。GTD 没有编辑器,数据都是
// 落盘过的(gtd_save 里写),这里只补一次 sync —— 启动器接上进程后不留缓冲余地。
static void leave_to_launcher() {
    sync();
    g_should_quit = true;
}

// ===========================================================================
// 背光浮层(顶排 ◯/⬠):与 pjournal / 启动器逐字一致
// ===========================================================================

// 最低 5%:这台机器的背光是 raw PWM,又没有独立亮度键,调到全黑就再也摸不回来了。
static const int kBacklightLevels[] = {5, 10, 20, 30, 40, 50, 60, 70, 80, 90, 100};
static constexpr int kBacklightLevelCount =
    (int)(sizeof(kBacklightLevels) / sizeof(kBacklightLevels[0]));

static int g_bl_osd_track_w = 0;
static int g_bl_osd_bar_h = 0;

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

// 每次按键整块重画:控件就这几个,重画比跟踪一堆指针的失效情况省心。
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
    // box_raw 自带 4px 内边距,子控件的坐标是相对内容区的,高度得把这 8px 算进去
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
// 按键处理
// ===========================================================================

static void handle_gtd(int key) {
    // ── 文本输入类模式 ────────────────────────────────────────────────
    if(g_gtd.mode == GtdMode::Add || g_gtd.mode == GtdMode::AddProject ||
       g_gtd.mode == GtdMode::AddContext || g_gtd.mode == GtdMode::AddTag) {
        if(key == KEY_CTRL_ENTER) key = '\n';
        if(gtd_input_key(key)) return;
        if(key == 27) {
            g_gtd.mode = GtdMode::List;
            g_gtd.pendingParent.clear();
            g_gtd.pendingProject.clear();
            render();
            return;
        }
        if(key == '\n' || key == '\r') {
            std::string text = g_gtd.input ? lv_textarea_get_text(g_gtd.input) : "";
            if(!text.empty() && utf8_valid(text)) {
                if(g_gtd.mode == GtdMode::AddProject) {
                    gtd_remember_project(text);
                } else if(g_gtd.mode == GtdMode::AddContext) {
                    gtd_remember_named("contexts", text);
                } else if(g_gtd.mode == GtdMode::AddTag) {
                    gtd_remember_named("tags", text);
                } else {
                    std::string status = g_gtd.view == 1 ? "doing" : (g_gtd.view == 2 ? "waiting" : "todo");
                    JsonValue t = gtd_new_task(text, status, g_gtd.pendingParent, g_gtd.pendingProject);
                    auto &tasks = g_gtd.data["tasks"];
                    if(g_gtd.insertAfter >= 0 && g_gtd.insertAfter < (int)tasks.size())
                        tasks.elements.insert(tasks.elements.begin() + g_gtd.insertAfter + 1, t);
                    else
                        tasks.pushBack(t);
                    if(!g_gtd.pendingProject.empty()) gtd_remember_project(g_gtd.pendingProject);
                }
                gtd_save();
            }
            g_gtd.mode = GtdMode::List;
            g_gtd.pendingParent.clear();
            g_gtd.pendingProject.clear();
            g_gtd.insertAfter = -1;
            gtd_rebuild();
            render();
            return;
        }
        return;
    }

    if(g_gtd.mode == GtdMode::Filter) {
        if(gtd_input_key(key)) return;
        if(key == 27) {
            g_gtd.filterText.clear();
            g_gtd.mode = GtdMode::List;
            gtd_rebuild();
            render();
            return;
        }
        if(key == '\n' || key == '\r') {
            g_gtd.filterText = g_gtd.input ? lv_textarea_get_text(g_gtd.input) : "";
            g_gtd.mode = GtdMode::List;
            g_gtd.sel = 0;
            g_gtd.scroll = 0;
            gtd_rebuild();
            render();
            return;
        }
        return;
    }

    if(g_gtd.mode == GtdMode::Rename || g_gtd.mode == GtdMode::RenameProject ||
       g_gtd.mode == GtdMode::RenameContext || g_gtd.mode == GtdMode::RenameTag) {
        if(gtd_input_key(key)) return;
        GtdMode back = g_gtd.mode == GtdMode::RenameProject ? GtdMode::List
                       : (g_gtd.mode == GtdMode::RenameContext ? GtdMode::ContextMgr
                                                               : GtdMode::TagMgr);
        if(key == 27) {
            g_gtd.mode = back;
            render();
            return;
        }
        if(key == '\n' || key == '\r') {
            std::string text = g_gtd.input ? lv_textarea_get_text(g_gtd.input) : "";
            if(!text.empty() && utf8_valid(text)) {
                if(g_gtd.mode == GtdMode::Rename) {
                    if(g_gtd.detailIdx >= 0 && g_gtd.detailIdx < (int)g_gtd.data["tasks"].size())
                        g_gtd.data["tasks"][g_gtd.detailIdx].set("title", text);
                } else if(g_gtd.mode == GtdMode::RenameProject) {
                    if(g_gtd.projectDrill >= 0 && g_gtd.projectDrill < (int)g_gtd.projectList.size()) {
                        std::string old = g_gtd.projectList[g_gtd.projectDrill];
                        auto &projs = g_gtd.data["projects"];
                        for(int i = 0; i < (int)projs.size(); ++i)
                            if(projs[i].asString() == old) projs[i] = JsonValue(text);
                        auto &tasks = g_gtd.data["tasks"];
                        for(int i = 0; i < (int)tasks.size(); ++i)
                            if(tasks[i]["project"].asString() == old) tasks[i].set("project", text);
                    }
                } else {
                    const char *arrKey = g_gtd.mode == GtdMode::RenameContext ? "contexts" : "tags";
                    const char *taskKey = g_gtd.mode == GtdMode::RenameContext ? "context" : nullptr;
                    std::string old = g_gtd.renameTarget;
                    auto &arr = g_gtd.data[arrKey];
                    for(int i = 0; i < (int)arr.size(); ++i)
                        if(arr[i].asString() == old) arr[i] = JsonValue(text);
                    auto &tasks = g_gtd.data["tasks"];
                    for(int i = 0; i < (int)tasks.size(); ++i) {
                        if(taskKey) {
                            if(tasks[i][taskKey].asString() == old) tasks[i].set(taskKey, text);
                        } else {
                            auto &tt = tasks[i]["tags"];
                            if(!tt.isArray()) continue;
                            for(int j = 0; j < (int)tt.size(); ++j)
                                if(tt[j].asString() == old) tt[j] = JsonValue(text);
                        }
                    }
                }
                gtd_save();
            }
            g_gtd.mode = back;
            if(back == GtdMode::List) gtd_rebuild();
            render();
            return;
        }
        return;
    }

    if(g_gtd.mode == GtdMode::Note) {
        if(key == KEY_CTRL_ENTER || key == 27) {
            if(key == KEY_CTRL_ENTER && g_gtd.detailIdx >= 0 &&
               g_gtd.detailIdx < (int)g_gtd.data["tasks"].size()) {
                g_gtd.data["tasks"][g_gtd.detailIdx].set(
                    "note", g_gtd.input ? lv_textarea_get_text(g_gtd.input) : "");
                gtd_save();
            }
            g_gtd.mode = GtdMode::Detail;
            render();
            return;
        }
        gtd_input_key(key);
        return;
    }

    // ── 弹窗类模式 ────────────────────────────────────────────────────
    if(g_gtd.mode == GtdMode::Picker) {
        int n = (int)g_gtd.pickerOpts.size();
        if(key == 27 || key == 'q') { g_gtd.mode = GtdMode::Detail; render(); return; }
        if(key == KEY_UP || key == 'k') { if(g_gtd.pickerSel > 0) g_gtd.pickerSel--; render(); return; }
        if(key == KEY_DOWN || key == 'j') { if(g_gtd.pickerSel < n - 1) g_gtd.pickerSel++; render(); return; }
        if(key == ' ' && k_gtd_fields[g_gtd.pickerField].type == 'g') {
            if(g_gtd.pickerToggled.count(g_gtd.pickerSel)) g_gtd.pickerToggled.erase(g_gtd.pickerSel);
            else g_gtd.pickerToggled.insert(g_gtd.pickerSel);
            render();
            return;
        }
        if(key == '\n' || key == '\r') {
            gtd_picker_commit();
            g_gtd.mode = GtdMode::Detail;
            render();
            return;
        }
        return;
    }

    if(g_gtd.mode == GtdMode::Calendar) {
        if(key == 27 || key == 'q') { g_gtd.mode = GtdMode::Detail; render(); return; }
        if(key == 'c' || key == 'C' || key == 127) {
            gtd_calendar_commit(true);
            g_gtd.mode = GtdMode::Detail;
            render();
            return;
        }
        if(key == '\n' || key == '\r') {
            gtd_calendar_commit(false);
            g_gtd.mode = GtdMode::Detail;
            render();
            return;
        }
        int days = gtd_days_in_month(g_gtd.calYear, g_gtd.calMonth);
        if(key == KEY_LEFT) { if(g_gtd.calSelDay > 1) g_gtd.calSelDay--; }
        else if(key == KEY_RIGHT) { if(g_gtd.calSelDay < days) g_gtd.calSelDay++; }
        else if(key == KEY_UP || key == 'k') { g_gtd.calSelDay -= 7; }
        else if(key == KEY_DOWN || key == 'j') { g_gtd.calSelDay += 7; }
        else if(key == KEY_PAGE_UP || key == 'h') {
            if(--g_gtd.calMonth < 1) { g_gtd.calMonth = 12; g_gtd.calYear--; }
        } else if(key == KEY_PAGE_DOWN || key == 'l') {
            if(++g_gtd.calMonth > 12) { g_gtd.calMonth = 1; g_gtd.calYear++; }
        }
        days = gtd_days_in_month(g_gtd.calYear, g_gtd.calMonth);
        if(g_gtd.calSelDay < 1) g_gtd.calSelDay = 1;
        if(g_gtd.calSelDay > days) g_gtd.calSelDay = days;
        render();
        return;
    }

    if(g_gtd.mode == GtdMode::Confirm) {
        if(key == '\n' || key == '\r') {
            GtdMode ret = g_gtd.confirmReturn;
            gtd_exec_confirm();
            g_gtd.mode = ret;
            render();
            return;
        }
        if(key == 27 || key == 'q') {
            g_gtd.confirm = GtdConfirm::None;
            g_gtd.mode = g_gtd.confirmReturn;
            render();
            return;
        }
        return;
    }

    if(g_gtd.mode == GtdMode::Help) {
        int n = (int)(sizeof(k_gtd_help) / sizeof(k_gtd_help[0]));
        if(key == KEY_UP || key == 'k') { if(g_gtd.helpScroll > 0) g_gtd.helpScroll--; render(); return; }
        if(key == KEY_DOWN || key == 'j') { if(g_gtd.helpScroll < n - 1) g_gtd.helpScroll++; render(); return; }
        g_gtd.mode = g_gtd.helpPrev;
        render();
        return;
    }

    if(g_gtd.mode == GtdMode::Summary) {
        // 单任务摘要才有可滚动的备注;全局统计是一块固定高度的表
        if(!g_gtd.summaryGlobal) {
            if(key == KEY_UP || key == 'k') { if(g_gtd.summaryScroll > 0) g_gtd.summaryScroll--; render(); return; }
            if(key == KEY_DOWN || key == 'j') { g_gtd.summaryScroll++; render(); return; }
        }
        g_gtd.mode = g_gtd.summaryPrev;
        render();
        return;
    }

    if(g_gtd.mode == GtdMode::Archive) {
        if(key == 27 || key == 'q') {
            if(g_gtd.archiveBrowsing) g_gtd.archiveBrowsing = false;
            else g_gtd.mode = GtdMode::List;
            render();
            return;
        }
        if(key == KEY_UP || key == 'k') {
            if(g_gtd.archiveBrowsing) { if(g_gtd.archiveViewSel > 0) g_gtd.archiveViewSel--; }
            else if(g_gtd.archiveSel > 0) g_gtd.archiveSel--;
            render();
            return;
        }
        if(key == KEY_DOWN || key == 'j') {
            if(g_gtd.archiveBrowsing) {
                if(g_gtd.archiveViewSel < (int)g_gtd.archiveTasks.size() - 1) g_gtd.archiveViewSel++;
            } else if(g_gtd.archiveSel < (int)g_gtd.archiveMonths.size() - 1) g_gtd.archiveSel++;
            render();
            return;
        }
        if(key == '\n' || key == '\r') {
            if(!g_gtd.archiveBrowsing && g_gtd.archiveSel >= 0 &&
               g_gtd.archiveSel < (int)g_gtd.archiveMonths.size()) {
                g_gtd.archiveViewMonth = g_gtd.archiveMonths[g_gtd.archiveSel];
                gtd_load_archive_month(g_gtd.archiveViewMonth);
                g_gtd.archiveBrowsing = true;
                g_gtd.archiveViewSel = 0;
            }
            render();
            return;
        }
        if((key == 'd' || key == 'D') && !g_gtd.archiveBrowsing && !g_gtd.archiveMonths.empty()) {
            gtd_begin_confirm("删除归档", g_gtd.archiveMonths[g_gtd.archiveSel] + " 的全部任务",
                              GtdConfirm::ArchiveMonth, GtdMode::Archive);
            render();
            return;
        }
        if(key == '?' || key == 'h') {
            g_gtd.helpScroll = 0;
            g_gtd.helpPrev = GtdMode::Archive;
            g_gtd.mode = GtdMode::Help;
            render();
            return;
        }
        return;
    }

    if(g_gtd.mode == GtdMode::ContextMgr || g_gtd.mode == GtdMode::TagMgr) {
        bool isCtx = g_gtd.mode == GtdMode::ContextMgr;
        auto &list = isCtx ? g_gtd.contextList : g_gtd.tagList;
        int &sel = isCtx ? g_gtd.ctxSel : g_gtd.tagSel;
        if(key == 27 || key == 'q') { g_gtd.mode = GtdMode::List; render(); return; }
        if(key == KEY_UP || key == 'k') { if(sel > 0) sel--; render(); return; }
        if(key == KEY_DOWN || key == 'j') { if(sel < (int)list.size() - 1) sel++; render(); return; }
        if((key == 'a' || key == 'A')) {
            g_gtd.mode = isCtx ? GtdMode::AddContext : GtdMode::AddTag;
            render();
            return;
        }
        if((key == 'r' || key == 'R') && sel >= 0 && sel < (int)list.size()) {
            g_gtd.renameTarget = list[sel];
            g_gtd.mode = isCtx ? GtdMode::RenameContext : GtdMode::RenameTag;
            render();
            return;
        }
        if((key == 'd' || key == 'D') && sel >= 0 && sel < (int)list.size()) {
            g_gtd.renameTarget = list[sel];
            gtd_begin_confirm(isCtx ? "删除情境" : "删除标签",
                              (isCtx ? "@" : "#") + list[sel], isCtx ? GtdConfirm::Context : GtdConfirm::Tag,
                              g_gtd.mode);
            render();
            return;
        }
        return;
    }

    // ── 详情模式 ─────────────────────────────────────────────────────
    if(g_gtd.mode == GtdMode::Detail) {
        if(g_gtd.detailIdx < 0 || g_gtd.detailIdx >= (int)g_gtd.data["tasks"].size()) {
            g_gtd.mode = GtdMode::List;
            render();
            return;
        }
        if(key == 27 || key == 'q') { g_gtd.mode = GtdMode::List; g_gtd.detailIdx = -1; render(); return; }
        if(key == KEY_UP || key == 'k') { if(g_gtd.detailField > 0) g_gtd.detailField--; render(); return; }
        if(key == KEY_DOWN || key == 'j') {
            if(g_gtd.detailField < k_gtd_field_count - 1) g_gtd.detailField++;
            render();
            return;
        }
        if(key == '?' || key == 'h') { g_gtd.helpScroll = 0; g_gtd.helpPrev = GtdMode::Detail; g_gtd.mode = GtdMode::Help; render(); return; }
        // s = 单任务摘要(与 ESP32 一致),S = 全局统计
        if(key == 's' || key == 'S') {
            g_gtd.summaryScroll = 0;
            g_gtd.summaryGlobal = (key == 'S');
            g_gtd.summaryPrev = GtdMode::Detail;
            g_gtd.mode = GtdMode::Summary;
            render();
            return;
        }
        if(key == 'd' || key == 'D') {
            gtd_begin_confirm("删除任务", g_gtd.data["tasks"][g_gtd.detailIdx]["title"].asString(),
                              GtdConfirm::Task, GtdMode::List);
            render();
            return;
        }
        if(key == ' ') {
            gtd_cycle_status(g_gtd.data["tasks"][g_gtd.detailIdx]);
            gtd_save();
            render();
            return;
        }
        if(key == '\n' || key == '\r') {
            const GtdField &f = k_gtd_fields[g_gtd.detailField];
            if(f.type == 'p' || f.type == 't' || f.type == 'j' || f.type == 'c' || f.type == 'g' ||
               f.type == 'n') {
                gtd_open_picker(g_gtd.detailField);
                render();
                return;
            }
            if(f.type == 'd') { gtd_open_calendar(); render(); return; }
            if(f.type == 's') { g_gtd.mode = GtdMode::Rename; render(); return; }
            if(f.type == 'm') { g_gtd.mode = GtdMode::Note; render(); return; }
            return;
        }
        return;
    }

    if(g_gtd.mode != GtdMode::List) return;

    // ── 列表模式 ─────────────────────────────────────────────────────
    bool projectList = gtd_project_list_page();
    if(key == 27 || key == 'q') {
        if(!g_gtd.multiSel.empty()) {
            g_gtd.multiSel.clear();
            g_gtd.multiAnchor = -1;
        } else if(g_gtd.view == 3 && g_gtd.projectDrill >= 0) {
            g_gtd.projectDrill = -1;
            g_gtd.sel = 0;
            g_gtd.scroll = 0;
            g_gtd.folded.clear();
            gtd_rebuild();
        } else {
            // GTD 是叶子 app:列表最外层再按返回就是回启动器
            leave_to_launcher();
            return;
        }
        render();
        return;
    }
    if(key >= '1' && key <= '5') {
        g_gtd.view = key - '1';
        g_gtd.sel = 0;
        g_gtd.scroll = 0;
        g_gtd.projectDrill = -1;
        g_gtd.folded.clear();
        g_gtd.multiSel.clear();
        g_gtd.multiAnchor = -1;
        gtd_rebuild();
        render();
        return;
    }
    if(key == KEY_LEFT) { gtd_cycle_view(-1); render(); return; }
    if(key == KEY_RIGHT) { gtd_cycle_view(1); render(); return; }
    if(key == KEY_SHIFT_DOWN || key == KEY_SHIFT_UP) {
        int n = projectList ? (int)g_gtd.projectList.size() : (int)g_gtd.filtered.size();
        if(key == KEY_SHIFT_DOWN && g_gtd.sel < n - 1) {
            if(g_gtd.multiAnchor < 0) g_gtd.multiAnchor = g_gtd.sel;
            g_gtd.sel++;
        } else if(key == KEY_SHIFT_UP && g_gtd.sel > 0) {
            if(g_gtd.multiAnchor < 0) g_gtd.multiAnchor = g_gtd.sel;
            g_gtd.sel--;
        }
        g_gtd.multiSel.clear();
        int a = std::min(g_gtd.multiAnchor, g_gtd.sel);
        int b = std::max(g_gtd.multiAnchor, g_gtd.sel);
        if(projectList) {
            for(int i = a; i <= b && i < (int)g_gtd.projectList.size(); ++i)
                g_gtd.multiSel.insert(g_gtd.projectList[i]);
        } else {
            auto &tasks = g_gtd.data["tasks"];
            for(int i = a; i <= b && i < (int)g_gtd.filtered.size(); ++i)
                g_gtd.multiSel.insert(tasks[g_gtd.filtered[i]]["id"].asString());
        }
        render();
        return;
    }
    if(key == KEY_UP || key == KEY_DOWN) {
        g_gtd.multiSel.clear();
        g_gtd.multiAnchor = -1;
        int n = projectList ? (int)g_gtd.projectList.size() : (int)g_gtd.filtered.size();
        if(key == KEY_UP && g_gtd.sel > 0) g_gtd.sel--;
        if(key == KEY_DOWN && g_gtd.sel < n - 1) g_gtd.sel++;
        render();
        return;
    }
    if(key == '\t') {
        g_gtd.view = (g_gtd.view + 1) % 5;
        g_gtd.sel = 0;
        g_gtd.scroll = 0;
        g_gtd.projectDrill = -1;
        g_gtd.folded.clear();
        gtd_rebuild();
        render();
        return;
    }
    if(key == '?') {
        g_gtd.helpScroll = 0;
        g_gtd.helpPrev = GtdMode::List;
        g_gtd.mode = GtdMode::Help;
        render();
        return;
    }
    if(key == 'z' || key == 'Z') {
        if(gtd_in_project_drill()) {
            if(key == 'Z') {
                if((int)g_gtd.folded.size() < (int)g_gtd.treeOrder.size()) {
                    for(int i = 0; i < (int)g_gtd.treeDepth.size(); ++i)
                        if(gtd_has_children(i)) g_gtd.folded.insert(i);
                } else {
                    g_gtd.folded.clear();
                }
            } else if(g_gtd.sel < (int)g_gtd.visPos.size()) {
                int pos = g_gtd.visPos[g_gtd.sel];
                if(gtd_has_children(pos)) {
                    if(g_gtd.folded.count(pos)) g_gtd.folded.erase(pos);
                    else g_gtd.folded.insert(pos);
                }
            }
            gtd_rebuild_visible();
            gtd_clamp_sel();
        }
        render();
        return;
    }
    if(key == '/') {
        if(!g_gtd.filterText.empty()) {
            g_gtd.filterText.clear();
            gtd_rebuild();
            render();
            return;
        }
        g_gtd.mode = GtdMode::Filter;
        render();
        return;
    }
    if(key == 'c' || key == 'C') {
        gtd_build_context_list();
        g_gtd.ctxSel = 0;
        g_gtd.mode = GtdMode::ContextMgr;
        render();
        return;
    }
    if(key == 't' || key == 'T') {
        gtd_build_tag_list();
        g_gtd.tagSel = 0;
        g_gtd.mode = GtdMode::TagMgr;
        render();
        return;
    }
    if(key == 'A') {
        ensure_dir_path(gtd_archive_dir());
        gtd_load_archive_months();
        g_gtd.archiveSel = 0;
        g_gtd.archiveBrowsing = false;
        g_gtd.mode = GtdMode::Archive;
        render();
        return;
    }
    if(key == 'E') {
        std::string path = gtd_dir() + "/gtd-export.md";
        ensure_dir_path(gtd_dir());
        g_gtd.notice = safe_write_file(path, gtd_export_md()) ? "已导出 " + path : "导出失败";
        render();
        return;
    }
    // s = 单任务摘要(与 ESP32 的 M_SUMMARY 一致),S = 全局统计
    if((key == 's' || key == 'S') && !projectList && !g_gtd.filtered.empty()) {
        g_gtd.summaryScroll = 0;
        g_gtd.summaryGlobal = (key == 'S');
        g_gtd.summaryPrev = GtdMode::List;
        g_gtd.mode = GtdMode::Summary;
        render();
        return;
    }
    if((key == 'n' || key == 'N') && projectList) {
        g_gtd.mode = GtdMode::AddProject;
        render();
        return;
    }
    if((key == 'r' || key == 'R') && projectList) {
        if(g_gtd.sel >= 0 && g_gtd.sel < (int)g_gtd.projectList.size()) {
            g_gtd.projectDrill = g_gtd.sel;
            g_gtd.renameTarget = g_gtd.projectList[g_gtd.sel];
            g_gtd.mode = GtdMode::RenameProject;
            render();
            return;
        }
    }
    if((key == 'd' || key == 'D') && projectList) {
        if(g_gtd.sel >= 0 && g_gtd.sel < (int)g_gtd.projectList.size()) {
            std::string name = g_gtd.projectList[g_gtd.sel];
            // 项目里还有任务就不给删(ESP32 同一条守则),免得把任务的项目归属一并抹掉
            if(gtd_project_task_count(name) > 0) {
                g_gtd.notice = "项目非空，无法删除";
                render();
                return;
            }
            g_gtd.projectDrill = g_gtd.sel;
            gtd_begin_confirm("删除项目", name, GtdConfirm::Project);
            render();
            return;
        }
    }
    if(key == '\n' || key == '\r') {
        if(projectList) {
            if(g_gtd.sel >= 0 && g_gtd.sel < (int)g_gtd.projectList.size()) {
                g_gtd.projectDrill = g_gtd.sel;
                g_gtd.sel = 0;
                g_gtd.scroll = 0;
                g_gtd.folded.clear();
                gtd_rebuild();
            }
        } else {
            gtd_open_detail();
        }
        render();
        return;
    }
    if(projectList) { render(); return; }

    // a = 同级添加(继承选中任务的父与项目,插在它后面);i = 加子任务
    if(key == 'a' || key == 'A') {
        if(!g_gtd.filtered.empty()) {
            int idx = g_gtd.filtered[g_gtd.sel];
            g_gtd.pendingParent = g_gtd.data["tasks"][idx]["parent"].asString();
            g_gtd.insertAfter = idx;
        } else {
            g_gtd.pendingParent.clear();
            g_gtd.insertAfter = -1;
        }
        g_gtd.pendingProject = gtd_in_project_drill() ? g_gtd.projectList[g_gtd.projectDrill] : std::string();
        g_gtd.mode = GtdMode::Add;
        render();
        return;
    }
    if((key == 'i' || key == 'I') && !g_gtd.filtered.empty()) {
        int idx = g_gtd.filtered[g_gtd.sel];
        g_gtd.pendingParent = g_gtd.data["tasks"][idx]["id"].asString();
        g_gtd.insertAfter = idx;
        g_gtd.pendingProject = gtd_in_project_drill() ? g_gtd.projectList[g_gtd.projectDrill]
                                                      : g_gtd.data["tasks"][idx]["project"].asString();
        g_gtd.mode = GtdMode::Add;
        render();
        return;
    }
    if((key == 'r' || key == 'R') && !g_gtd.filtered.empty()) {
        g_gtd.detailIdx = g_gtd.filtered[g_gtd.sel];
        g_gtd.mode = GtdMode::Rename;
        render();
        return;
    }
    if((key == 'd' || key == 'D') && !g_gtd.filtered.empty()) {
        if(!g_gtd.multiSel.empty()) {
            gtd_begin_confirm("批量删除", std::to_string((int)g_gtd.multiSel.size()) + " 个任务", GtdConfirm::Tasks);
        } else {
            g_gtd.detailIdx = g_gtd.filtered[g_gtd.sel];
            gtd_begin_confirm("删除任务", g_gtd.data["tasks"][g_gtd.detailIdx]["title"].asString(),
                              GtdConfirm::Task);
        }
        render();
        return;
    }
    if(key == ' ' && !g_gtd.filtered.empty()) {
        gtd_cycle_status(g_gtd.data["tasks"][g_gtd.filtered[g_gtd.sel]]);
        gtd_save();
        gtd_rebuild();
        render();
        return;
    }
    if(!g_gtd.filtered.empty() && g_gtd.view != 4) {
        auto &tasks = g_gtd.data["tasks"];
        int cur = g_gtd.filtered[g_gtd.sel];
        if((key == 'j' || key == 'J') && g_gtd.sel > 0) {
            int above = g_gtd.filtered[g_gtd.sel - 1];
            std::swap(tasks.elements[cur], tasks.elements[above]);
            g_gtd.sel--;
            gtd_save();
            gtd_rebuild();
        } else if((key == 'k' || key == 'K') && g_gtd.sel < (int)g_gtd.filtered.size() - 1) {
            int below = g_gtd.filtered[g_gtd.sel + 1];
            std::swap(tasks.elements[cur], tasks.elements[below]);
            g_gtd.sel++;
            gtd_save();
            gtd_rebuild();
        } else if(key == 'h' || key == 'H') {
            // 升一级:认祖父当爹。已经是顶层(parent 为空)就什么都不做。
            std::string pid = tasks[cur]["parent"].asString();
            if(!pid.empty()) {
                std::string gid;
                for(int i = 0; i < (int)tasks.size(); ++i)
                    if(tasks[i]["id"].asString() == pid) { gid = tasks[i]["parent"].asString(); break; }
                std::string id = tasks[cur]["id"].asString();
                tasks[cur].set("parent", gid);
                gtd_save();
                gtd_rebuild();
                gtd_reselect(id);
            }
        } else if(key == 'l' || key == 'L') {
            // 降一级:认「上一个同层兄弟」当爹,不是上一「行」。上一行可能是自己的
            // 孩子或者更深的节点,认它当爹深度会一次跳好几级。
            int d = g_gtd.sel < (int)g_gtd.depth.size() ? g_gtd.depth[g_gtd.sel] : 0;
            int sib = -1;
            for(int i = g_gtd.sel - 1; i >= 0; --i) {
                if(g_gtd.depth[i] < d) break;  // 走到更浅的一层,说明上面没有同层兄弟了
                if(g_gtd.depth[i] == d) { sib = g_gtd.filtered[i]; break; }
            }
            if(sib >= 0) {
                std::string id = tasks[cur]["id"].asString();
                tasks[cur].set("parent", tasks[sib]["id"].asString());
                gtd_save();
                gtd_rebuild();
                gtd_reselect(id);
            }
        }
    }
    render();
}

static void handle_key(int key) {
    // 顶排 △(115)短按 = 回到启动器。这个键的含义只有一个,不管当前开着什么浮层都是它。
    if(key == KEY_BACK_TO_LAUNCHER) { leave_to_launcher(); return; }
    // 顶排 ✕(114)长按的 KEY_POWER:电源菜单只在启动器里有,这里直接吞掉。
    if(key == KEY_POWER) return;
    // 顶排 ◯/⬠:调背光,顺便亮一下浮层
    if(key == KEY_BACKLIGHT_UP || key == KEY_BACKLIGHT_DOWN) {
        backlight_osd_step(key == KEY_BACKLIGHT_UP ? 1 : -1);
        return;
    }
    // 背光浮层是非模态的:Esc 只收浮层,其余按键先把浮层收掉再照常下发。
    if(g_bl_osd_until) {
        if(key == 27) { backlight_osd_hide(); return; }
        backlight_osd_hide();
    }
    // Ctrl+Shift 轻点:切 rime 方案
    if(key == KEY_IM_SWITCH) {
        if(typix_ime().switch_schema()) update_ime_bar();
        return;
    }
    TypixIme &ime = typix_ime();
    if(ime.active()) {
        if(key == KEY_FULLWIDTH_TOGGLE) { ime.toggle_fullwidth(); update_ime_bar(); return; }
        if(key == KEY_TRAD_TOGGLE) { ime.toggle_trad(); update_ime_bar(); return; }
        if(key == KEY_LSHIFT_TAP) { ime.toggle_english(); update_ime_bar(); return; }
    }
    if(key == KEY_HELP) key = '?';  // 键盘上的帮助键与 '?' 同义
    handle_gtd(key);
}

// ===========================================================================
// 触摸
// ===========================================================================

static int tap_ime_candidate(int x, int y, bool *in_bar) {
    *in_bar = false;
    if(!g_ime_bar || !g_ime_cands || g_ime_cand_spans.empty()) return -1;
    if(lv_obj_has_flag(g_ime_bar, LV_OBJ_FLAG_HIDDEN)) return -1;
    lv_area_t bb {}, ca {};
    lv_obj_get_coords(g_ime_bar, &bb);
    lv_obj_get_coords(g_ime_cands, &ca);
    if(x < bb.x1 || x > bb.x2 || y < bb.y1 || y > bb.y2) return -1;
    *in_bar = true;
    if(x < ca.x1 || x > ca.x2 || y < ca.y1 || y > ca.y2) return -1;
    int rel = x - ca.x1;
    for(const ImeCandSpan &s : g_ime_cand_spans)
        if(rel >= s.lo && rel < s.hi) return s.idx;
    return -1;
}

// ===========================================================================
// linux_input.cpp 要的那几个符号(它只声明,不依赖任何界面实现)
// ===========================================================================

// 小智浮层的过桥:把本文件的 static(root/字体/配色/尺寸)交给共用的 voice_overlay
// (pjournal 树 src/voice_overlay.cpp,13 个 app 一份)。
static voice_overlay::Style gtd_voice_style() {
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
    return st;  // GTD 没有全屏模态,不需要 blocked
}

extern "C" void app_ui_handle_key(int key) {
    // 小智浮层贴在屏幕最上面,返回键先收它(会话在 daemon 那边照跑)。
    if(voice_overlay::handle_key(key)) return;
    handle_key(key);
}

extern "C" void app_ui_request_quit() {
    g_should_quit = true;
}

// 只认「列表最外层」:Ctrl+Q 只有在没有输入框、没有子界面的地方才退得出去
extern "C" bool app_ui_is_main_screen() {
    return g_gtd.mode == GtdMode::List;
}

// 按住空格说话。只有底下开着文本输入行的时候才接管 —— 列表/详情那些地方长按空格
// 本来就该什么都不发生(退格抹掉 tty 已经打进输入行的那个空格、开录、松手收尾都在
// voice_hold 里,和日记那几家共用一份)。
extern "C" bool app_ui_voice_hold_begin() {
    if(!g_gtd.input) return false;
    return voice_hold_begin();
}

extern "C" void app_ui_voice_hold_end() { voice_hold_end(); }

// ===========================================================================
// 对外接口
// ===========================================================================

void gtd_ui_create() {
    srand((unsigned)time(nullptr));
    apply_theme_values();
    g_root = lv_screen_active();
    lv_obj_remove_style_all(g_root);
    lv_obj_remove_flag(g_root, LV_OBJ_FLAG_SCROLLABLE);
    typix_ime().begin();
    typix_ime().set_width_fn(ime_measure_width);
    load_fonts();
    gtd_load();
    gtd_auto_archive();
    gtd_rebuild();
    render();
}

void gtd_ui_tick() {
    // 小智浮层(长按空格 / 顶排 △ 叫起来的那个):照 daemon 写在 state/phase 里的短词画。
    voice_overlay::tick(gtd_voice_style());

    // 背光浮层停手一会儿就自己消失,和显示器上的亮度指示一样
    if(g_bl_osd_until && (int32_t)(lv_tick_get() - g_bl_osd_until) >= 0) backlight_osd_hide();

    // 状态栏右侧:时间 / 输入法 / WiFi / 电池。每 5ms 跑一次,只在文案真的变了才写标签。
    static std::string last_right;
    static uint32_t next_right_ms = 0;
    uint32_t now = lv_tick_get();
    if(next_right_ms == 0 || (int32_t)(now - next_right_ms) >= 0) {
        next_right_ms = now + 5000;
        std::string right = gtd_right_text();
        if(right != last_right && g_status_right) {
            lv_label_set_text(g_status_right, right.c_str());
            // 右边变宽变窄(中英切换、电量位数)都要把左边提示的宽度重算一次
            status_trim_left();
        }
        last_right = right;
    }
    // 输入法状态(中/英、组字)也在右侧那串里,但它的变化不归 5s 的钟点管——中英切换
    // 后要立刻反映到状态栏,不能等下一次到期。发现变了就把下一次刷新提前到现在。
    static std::string last_ime;
    std::string ime = ime_status_text();
    if(ime != last_ime) {
        last_ime = ime;
        next_right_ms = 0;
    }

    // 语音听写:识别结果落到底下那个输入行,录音/识别期间状态栏借给它,出错留 3 秒
    // (错误要看得见,不然长按半天没反应和「服务没起来」没法区分)。tick 每 5ms 跑一次,
    // 所以只在文案真的变了才写状态栏。
    static int voice_bar = 0;  // 0=没占用 1=录音/识别中 2=错误留字
    static uint32_t voice_bar_until = 0;
    static std::string voice_bar_applied;
    std::string verr;
    voice_hold_poll(g_gtd.input, verr);
    std::string voice_bar_text;
    if(!verr.empty()) {
        voice_bar = 2;
        voice_bar_until = lv_tick_get() + 3000;
        voice_bar_text = verr;
    } else if(voice_active()) {
        voice_bar = 1;
        voice_bar_text = voice_status_text();
    } else if(voice_bar == 1) {
        voice_bar = 0;
        voice_bar_text = gtd_input_left_hint();
    } else if(voice_bar == 2 && (int32_t)(lv_tick_get() - voice_bar_until) >= 0) {
        voice_bar = 0;
        voice_bar_text = gtd_input_left_hint();
    }
    if(!voice_bar_text.empty() && voice_bar_text != voice_bar_applied) {
        status_left(voice_bar_text);
        voice_bar_applied = voice_bar_text;
    }
}

bool gtd_ui_should_quit() {
    return g_should_quit;
}

void gtd_ui_tap(int x, int y, lv_obj_t *obj) {
    bool in_bar = false;
    int cand = tap_ime_candidate(x, y, &in_bar);
    // 选字就是按数字键,不用另开端口
    if(cand >= 0 && cand <= 8) { handle_key('1' + cand); return; }
    if(in_bar) return;  // 点在候选框上但没落在候选里,别穿到下面的界面去

    // 挂在控件上的动作(列表行)。动作多半会 render() 把界面整片重建,所以先把
    // std::function 拷出来再调——不然它可能在自己的调用栈里把承载自己的对象删掉。
    if(TapFn *fn = tap_find(obj)) {
        TapFn f = *fn;
        f(x, y);
    }
}
