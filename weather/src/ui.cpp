#include "ui.h"

#include "app.h"
#include "backlight.h"
#include "cities.h"
#include "font_manager.h"
#include "icons.h"
#include "key_codes.h"
#include "settings.h"
#include "theme.h"
#include "voice_overlay.h"

#include <lvgl.h>
#include <ft2build.h>
#include FT_FREETYPE_H

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <functional>
#include <string>
#include <unistd.h>
#include <vector>

// ===========================================================================
// 版面
// ===========================================================================
//
// 单栏分页:一页只放一个主题,字尽量放大 —— 早先把实况、逐小时、未来、空气四块挤
// 在一屏两栏里,字小到看不清。设计稿就是整块屏 1024 × 768:横向正好是屏宽、不缩放,
// 纵向所有尺寸都过 ui_px() 随界面字号同比例放大(见 pjournal-lvgl-ui-scaling-rule)。
//
// 点击落在哪个控件上靠的不是控件回调,而是下面那张手工维护的命中表:界面每帧整片
// 重建,回调跟着控件一起埋掉,留着反而容易悬空。反查时从后往前扫(后画的在上面)。

static constexpr int kDesignW = 1024;
static constexpr int kDesignH = 768;

static constexpr int kMargin = 24;                        // 左右留白
static constexpr int kContentW = kDesignW - 2 * kMargin;  // 976

static constexpr int kHeaderY = 6;
static constexpr int kHeaderH = 52;
static constexpr int kStripY = 62;
static constexpr int kStripH = 36;
static constexpr int kTopBare = 66;     // 没有状态条时内容区的起点
static constexpr int kTopStrip = 106;   // 有状态条时
static constexpr int kFooterY = 712;    // 底部翻页条
static constexpr int kFooterH = 46;
static constexpr int kBottom = kFooterY - 12;   // 内容区下沿

static constexpr int kRefFont = 34;     // 设计稿基准字号

static lv_obj_t *g_root = nullptr;
static lv_obj_t *g_layer = nullptr;   // 主界面,每帧重建
static lv_obj_t *g_modal = nullptr;   // 浮层,和主界面分开重建

// 十支字体:三档图标 + 三档数字 + 四档正文。字号都过 ui_px(),跟着界面字号走。
// 单栏之后每个数字都有一整行可用,所以数字档比早先大了一大截。
static lv_font_t *g_f_icon_xl = nullptr;   // 实况页大图标
static lv_font_t *g_f_icon_md = nullptr;   // 逐小时图标
static lv_font_t *g_f_icon_sm = nullptr;   // 未来几天图标
static lv_font_t *g_f_num_xl = nullptr;    // 实况温度
static lv_font_t *g_f_num_lg = nullptr;    // AQI 数值
static lv_font_t *g_f_num_md = nullptr;    // 明细值 / 逐小时温度
static lv_font_t *g_f_title = nullptr;     // 卡片标题 / 天气现象
static lv_font_t *g_f_md = nullptr;        // 最高最低 / 未来温度
static lv_font_t *g_f_sm = nullptr;        // 小字正文
static lv_font_t *g_f_xs = nullptr;        // 标签 / 备注

static int g_scale = 100;
static int g_ox = 0;   // 设计坐标 → 屏幕坐标的平移(屏比 1024 宽时居中)
static int g_oy = 0;

static bool g_should_quit = false;

// ---- 分页(只归界面自己管)--------------------------------------------------
enum class Page { Now, Hourly, Daily, Air };
static Page g_page = Page::Now;
static constexpr int kPageCount = 4;
static const char *const kPageNames[] = {"实况", "逐小时", "未来", "空气"};

static void page_step(int dir) {
    const int p = ((int)g_page + dir) % kPageCount;
    g_page = (Page)((p + kPageCount) % kPageCount);
}

// ---- 浮层状态(只归界面自己管)--------------------------------------------
// 这里没有电源菜单:重启/关机由启动器管,app 里再来一份是重复的,而且 app 是启动器
// exec 出来的,退出去(退出键)就回到启动器了,在那儿断电更顺。
enum class Modal { None, Search, Index, Warning, Help };
static Modal g_modal_kind = Modal::None;
static int g_index_sel = 0;      // 生活指数详情看的是第几条
static int g_warning_sel = 0;    // 预警详情翻到第几条

// 浮层底板在屏幕上的矩形。点在这块外面 = 点框外取消,点在里面(哪怕落在文字上)
// 什么都不做 —— 不然点一下浮层中间的说明文字就把浮层关了。
static int g_panel_x0 = 0, g_panel_y0 = 0, g_panel_x1 = 0, g_panel_y1 = 0;
static bool g_panel_valid = false;

// 底部的临时提示条(「正在刷新…」之类),到点自己消失。
static std::string g_notice;
static unsigned long long g_notice_until = 0;

// 背光浮层
static lv_obj_t *g_osd = nullptr;
static unsigned long long g_osd_until = 0;

// ---- 重绘判断 --------------------------------------------------------------
// 界面自己改状态(开浮层、翻选中项)不会动 g_rev —— 那是后台线程的计数器。这些
// 改动一律把 g_dirty 立起来,下一圈 ui_tick 就会重画。少了它,按 h 开帮助浮层要
// 等到下一分钟时钟翻格才画出来。
static bool g_dirty = true;
static unsigned long long g_last_rev = ~0ull;
static bool g_last_osd = false;
static bool g_last_notice = false;
static int g_last_hhmm = -1;   // 顶栏有分钟级的时钟,过一分钟得重画一次

// ---- 命中表 ----------------------------------------------------------------
namespace {

struct Hit {
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    std::function<void()> fn;
};

std::vector<Hit> g_hits;
bool g_hits_on = true;

}  // namespace

static void hit(int x0, int y0, int x1, int y1, std::function<void()> fn) {
    if(!g_hits_on) return;
    g_hits.push_back({x0, y0, x1, y1, std::move(fn)});
}

static bool dispatch_hit(int x, int y) {
    for(size_t i = g_hits.size(); i-- > 0;) {
        const Hit &h = g_hits[i];
        if(x >= h.x0 && x < h.x1 && y >= h.y0 && y < h.y1) {
            if(h.fn) h.fn();
            return true;
        }
    }
    return false;
}

// ===========================================================================
// 缩放 / 坐标
// ===========================================================================

int ui_px(int base) { return (base * g_scale + 50) / 100; }

static int SX(int dx) { return g_ox + dx; }
static int SY(int dy) { return g_oy + ui_px(dy); }

static int screen_w() {
    lv_display_t *d = lv_display_get_default();
    return d ? lv_display_get_horizontal_resolution(d) : kDesignW;
}

static int screen_h() {
    lv_display_t *d = lv_display_get_default();
    return d ? lv_display_get_vertical_resolution(d) : 768;
}

static int line_h(lv_font_t *f) {
    return lv_font_get_line_height(f ? f : LV_FONT_DEFAULT);
}

// 按给定宽度算一段文字换行后要多高。预警标题长短差得远(短的四五字、长的十七八字),
// 底下那行"发布单位 · 时间"如果按固定一行高来摆,长标题折成两行就会糊上去。
static int wrapped_h(const std::string &text, lv_font_t *f, int max_w) {
    lv_point_t sz {};
    lv_text_get_size(&sz, text.c_str(), f ? f : LV_FONT_DEFAULT, 0, 0, max_w, LV_TEXT_FLAG_NONE);
    return (int)sz.y;
}

// 和风的 ISO8601 → 界面上看的 "2026-09-26 09:00"。预警的发布时间原样印出来是
// "2026-09-26T09:00+08:00",在一行备注里又长又不好读。
static std::string friendly_time(const std::string &iso) {
    if(iso.find('T') == std::string::npos) return iso;
    return iso_date_ymd(iso) + " " + iso_hour(iso);
}

// ===========================================================================
// 控件原语
// ===========================================================================

static lv_obj_t *label(lv_obj_t *parent, const std::string &text, lv_font_t *f,
                       lv_color_t c) {
    lv_obj_t *o = lv_label_create(parent);
    lv_label_set_text(o, text.c_str());
    lv_obj_set_style_text_font(o, f ? f : LV_FONT_DEFAULT, 0);
    lv_obj_set_style_text_color(o, c, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

// 一行字:给定左上角和一个宽度,横向按 align 对齐,超长按 mode 处理。
static lv_obj_t *put(lv_obj_t *parent, const std::string &text, int x, int y, int w,
                     lv_text_align_t align, lv_font_t *f, lv_color_t c,
                     lv_label_long_mode_t mode = LV_LABEL_LONG_CLIP) {
    lv_obj_t *o = label(parent, text, f, c);
    lv_obj_set_pos(o, x, y);
    if(w > 0) {
        lv_obj_set_width(o, w);
        lv_obj_set_style_text_align(o, align, 0);
        lv_label_set_long_mode(o, mode);
        // DOT 得有个定高的盒子才知道在哪一行收省略号。高度留在 SIZE_CONTENT 的话
        // 盒子跟着文字一起长高,"…" 永远轮不到,长文字就横着压到下一行上去
        // (搜索列表里"已添加 · 再按删掉"就是这么糊掉"再按/删掉"的)。
        if(mode == LV_LABEL_LONG_DOT) lv_obj_set_height(o, line_h(f));
    }
    return o;
}

// 在一段给定的行高里把字垂直居中。LVGL 的 label 从内容区顶端开始画,想让它在行里
// 居中就得自己把 y 抬上去。
static void put_mid(lv_obj_t *parent, const std::string &text, int x, int row_y, int row_h,
                    int w, lv_text_align_t align, lv_font_t *f, lv_color_t c,
                    lv_label_long_mode_t mode = LV_LABEL_LONG_CLIP) {
    const int y = row_y + (row_h - line_h(f)) / 2;
    put(parent, text, x, y, w, align, f, c, mode);
}

static lv_obj_t *rect(lv_obj_t *parent, int x, int y, int w, int h, lv_color_t c,
                      lv_opa_t opa = LV_OPA_COVER, int radius = 0) {
    if(w <= 0 || h <= 0) return nullptr;
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, c, 0);
    lv_obj_set_style_bg_opa(o, opa, 0);
    lv_obj_set_style_radius(o, radius, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

// 一张卡片。底色走 theme_card()(从 bg↔fg 插值:暗色主题下比底色亮一点、亮色
// 主题下比底色暗一点,两个方向都对)。
static lv_obj_t *card(lv_obj_t *parent, int x, int y, int w, int h, int radius) {
    return rect(parent, x, y, w, h, theme_card(), LV_OPA_COVER, radius);
}

// ===========================================================================
// 小工具
// ===========================================================================

// 先取整再格式化,免得 -0.4℃ 显示成「-0°」。
static std::string fmt_temp(double t) {
    char b[16];
    snprintf(b, sizeof b, "%d°", (int)std::lround(t));
    return b;
}

static std::string fmt_num(double t) {
    char b[16];
    snprintf(b, sizeof b, "%d", (int)std::lround(t));
    return b;
}

// 温度色阶:冷蓝 → 暖红。锚点照体感挑,不是线性的。
static lv_color_t temp_color(double t) {
    static const double anchors[] = {-15, -5, 0, 8, 16, 24, 30, 38};
    static const uint32_t cols[] = {0x2E5BFF, 0x4AA3FF, 0x36C6D9, 0x3FBF6F,
                                    0xC2C43F, 0xF2A93B, 0xF2703B, 0xE03B3B};
    constexpr int n = (int)(sizeof anchors / sizeof anchors[0]);
    if(t <= anchors[0]) return lv_color_hex(cols[0]);
    if(t >= anchors[n - 1]) return lv_color_hex(cols[n - 1]);
    for(int i = 0; i + 1 < n; ++i) {
        if(t <= anchors[i + 1]) {
            const int pct = (int)((t - anchors[i]) * 100.0 / (anchors[i + 1] - anchors[i]));
            return color_mix(lv_color_hex(cols[i]), lv_color_hex(cols[i + 1]), pct);
        }
    }
    return lv_color_hex(cols[n - 1]);
}

// 现在是不是夜里。和风 v1 的实时接口只给一个 code,分昼夜的那几族就靠日出日落时刻
// 自己判 —— localTime=true 时接口给的也是当地时间,和本机时钟差不了多少。
static bool night_now(const CityWeather &cw) {
    if(cw.daily.empty()) return false;
    const std::string &rise = cw.daily[0].sunrise;
    const std::string &set = cw.daily[0].sunset;
    if(rise.size() < 5 || set.size() < 5) return false;
    tm lt{};
    const time_t now = time(nullptr);
    localtime_r(&now, &lt);
    char buf[8];
    snprintf(buf, sizeof buf, "%02d:%02d", lt.tm_hour, lt.tm_min);
    const std::string cur = buf;
    return cur < rise || cur > set;   // "HH:MM" 的字典序就是时间序
}

static std::string today_iso() {
    tm lt{};
    const time_t now = time(nullptr);
    localtime_r(&now, &lt);
    char buf[24];
    snprintf(buf, sizeof buf, "%04d-%02d-%02d", lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday);
    return buf;
}

static const char *const kWeekdayCn[] = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};

static std::string weekday_of_iso(const std::string &iso) {
    if(iso.size() < 10) return {};
    tm t{};
    t.tm_year = atoi(iso.substr(0, 4).c_str()) - 1900;
    t.tm_mon = atoi(iso.substr(5, 2).c_str()) - 1;
    t.tm_mday = atoi(iso.substr(8, 2).c_str());
    if(mktime(&t) == (time_t)-1) return {};
    return kWeekdayCn[t.tm_wday % 7];
}

// 「今天/明天/后天/周X」。手上现成有今天的日期串,比 icons.cpp 里那个按 ISO 算天数的
// day_label 直接。
static std::string rel_day(const std::string &iso, const std::string &today) {
    if(iso.size() < 10 || today.size() < 10) return weekday_of_iso(iso);
    const std::string d = iso.substr(0, 10);
    if(d == today) return "今天";
    tm a{}, b{};
    a.tm_year = atoi(today.substr(0, 4).c_str()) - 1900;
    a.tm_mon = atoi(today.substr(5, 2).c_str()) - 1;
    a.tm_mday = atoi(today.substr(8, 2).c_str());
    b.tm_year = atoi(d.substr(0, 4).c_str()) - 1900;
    b.tm_mon = atoi(d.substr(5, 2).c_str()) - 1;
    b.tm_mday = atoi(d.substr(8, 2).c_str());
    const time_t ta = mktime(&a), tb = mktime(&b);
    if(ta == (time_t)-1 || tb == (time_t)-1) return weekday_of_iso(d);
    const double days = difftime(tb, ta) / 86400.0;
    if(days > 0.5 && days < 1.5) return "明天";
    if(days > 1.5 && days < 2.5) return "后天";
    return weekday_of_iso(d);
}

static void set_notice(const std::string &text) {
    g_notice = text;
    g_notice_until = app_now_ms() + 2600;
}

// ===========================================================================
// 字体
// ===========================================================================

static bool face_has_weather(const std::string &path) {
    if(path.empty()) return false;
    FT_Library lib = nullptr;
    if(FT_Init_FreeType(&lib) != 0) return false;
    FT_Face face = nullptr;
    bool ok = false;
    if(FT_New_Face(lib, path.c_str(), 0, &face) == 0) {
        static const uint32_t probe[] = {0xE30D, 0xE302, 0xE318, 0xE31A, 0xE313};
        ok = true;
        for(uint32_t cp : probe)
            if(FT_Get_Char_Index(face, cp) == 0) {
                ok = false;
                break;
            }
        FT_Done_Face(face);
    }
    FT_Done_FreeType(lib);
    return ok;
}

static std::string ui_font_path() {
    std::string p = g_settings.font_file();
    if(p.empty() || access(p.c_str(), R_OK) != 0 || !g_fonts.supports_cjk(p))
        p = g_fonts.default_font_path();
    return p;
}

// 天气图标取自 nf-weather 区段(U+E300–E3EB)。设备上的 Go-LavaPropo-NF-R 有这个
// 区段,但用户完全可能把界面字体换成不含它的 —— 那就去扫出来的字体里另找一个。
static std::string icon_font_path(const std::string &primary) {
    if(face_has_weather(primary)) return primary;
    for(const FontInfo &f : g_fonts.fonts())
        if(face_has_weather(f.path)) return f.path;
    return primary;   // 一个都没有就还用它,大不了是几个豆腐块
}

// 可重复调用:主题或字号改了当场重来一遍。g_fonts.load() 按 (路径,字号,样式) 缓存,
// 参数没变时拿回的是同一个对象,不会一次一次地漏字体。
static void reload_fonts() {
    const int size = g_settings.ui_font_size();
    g_scale = size * 100 / kRefFont;
    if(g_scale < 72) g_scale = 72;
    // 上下限都卡在 100:设计稿的宽正好是屏宽 1024、高正好是屏高 768,两个方向都没有
    // 余地,再放大卡片就直接顶出屏幕(设备上 ui_font_size=42 → 123%)。
    if(g_scale > 100) g_scale = 100;

    const std::string path = ui_font_path();
    const std::string icons = icon_font_path(path);

    g_f_icon_xl = g_fonts.load(icons, ui_px(168));
    g_f_icon_md = g_fonts.load(icons, ui_px(62));
    g_f_icon_sm = g_fonts.load(icons, ui_px(52));
    g_f_num_xl = g_fonts.load(path, ui_px(132));
    g_f_num_lg = g_fonts.load(path, ui_px(96));
    g_f_num_md = g_fonts.load(path, ui_px(56));
    g_f_title = g_fonts.load(path, ui_px(38));
    g_f_md = g_fonts.load(path, ui_px(32));
    g_f_sm = g_fonts.load(path, ui_px(27));
    g_f_xs = g_fonts.load(path, ui_px(22));
}

// ===========================================================================
// 顶栏 + 状态条
// ===========================================================================

enum class Strip { None, Error, Warning };

static Strip strip_kind(const AppView &v) {
    if(v.load == LoadState::Failed) return Strip::Error;
    if(v.has_cur && !v.cur.error.empty()) return Strip::Error;
    if(v.has_cur && !v.cur.warnings.empty()) return Strip::Warning;
    return Strip::None;
}

static std::string city_name(const AppView &v) {
    if(v.cities.empty()) return "—";
    int i = v.city_index;
    if(i < 0) i = 0;
    if(i >= (int)v.cities.size()) i = (int)v.cities.size() - 1;
    return v.cities[(size_t)i].name;
}

static void draw_header(const AppView &v, bool interactive) {
    const int y = SY(kHeaderY);
    const int h = ui_px(kHeaderH);
    const int x = SX(kMargin);
    const int w = kContentW;

    // 城市名。点它开城市搜索浮层 —— 界面上没别的地方能加城市,这是主要入口。
    const std::string name = city_name(v);
    lv_font_t *f = g_f_title ? g_f_title : g_f_xs;
    const int name_w = ui_px(360);
    put(g_layer, name, x, y + (h - line_h(f)) / 2, name_w, LV_TEXT_ALIGN_LEFT, f,
        g_theme.heading, LV_LABEL_LONG_DOT);
    if(interactive)
        hit(x - ui_px(6), y, x + name_w, y + h, [] {
            g_modal_kind = Modal::Search;
            app_search_open();
        });

    // 右边一整行:日期 + 取数状态/上次更新时刻,右对齐到屏幕边。左边整块留给城市名,
    // 两段各自对齐到自己的边上,中间不许叠。
    tm lt{};
    const time_t now = time(nullptr);
    localtime_r(&now, &lt);
    char datebuf[48];
    snprintf(datebuf, sizeof datebuf, "%d月%d日 %s", lt.tm_mon + 1, lt.tm_mday,
             kWeekdayCn[lt.tm_wday % 7]);
    std::string meta = datebuf;
    const bool have_data = v.has_cur && v.cur.fetched;
    if(have_data) {
        if(!v.cur.updatedAt.empty()) meta += "   " + v.cur.updatedAt + " 更新";
        // 现在显示的是上次的数据、后台正在取新的 —— 让用户知道这个时间戳等下还会变。
        if(v.load == LoadState::Loading) meta += " · 刷新中…";
    } else if(v.load == LoadState::Loading) {
        meta += "   取数中…";
    }
    put_mid(g_layer, meta, x + name_w, y, h, w - name_w, LV_TEXT_ALIGN_RIGHT, g_f_sm,
            g_theme.muted);
}

// 顶栏下面那条:出错时是错误条,没出错但有预警时是预警条。两者占同一条,内容区的
// 起点统一由 content_top() 算,画的时候别各自拍脑袋。
static void draw_strip(const AppView &v, Strip kind, bool interactive) {
    if(kind == Strip::None) return;
    const int x = SX(kMargin);
    const int y = SY(kStripY);
    const int w = kContentW;
    const int h = ui_px(kStripH);

    if(kind == Strip::Error) {
        const lv_color_t c = lv_color_hex(0xE03B3B);
        const std::string msg = v.load == LoadState::Failed
                                    ? (v.last_error.empty() ? "取数失败" : v.last_error)
                                    : v.cur.error;
        rect(g_layer, x, y, w, h, c, (lv_opa_t)40, ui_px(8));
        rect(g_layer, x, y, ui_px(4), h, c, LV_OPA_COVER, ui_px(2));
        put_mid(g_layer, "取数失败:" + msg, x + ui_px(14), y, h, w - ui_px(24),
                LV_TEXT_ALIGN_LEFT, g_f_xs, g_theme.fg, LV_LABEL_LONG_DOT);
        return;
    }

    const WeatherWarning &w0 = v.cur.warnings[0];
    const lv_color_t c = lv_color_hex(warning_color(w0.color, w0.severity));
    std::string text = "预警:" + (w0.title.empty() ? w0.typeName : w0.title);
    text += v.cur.warnings.size() > 1
                ? "  (共 " + std::to_string(v.cur.warnings.size()) + " 条,点开看全部)"
                : "   点开看详情";
    rect(g_layer, x, y, w, h, c, (lv_opa_t)40, ui_px(8));
    rect(g_layer, x, y, ui_px(4), h, c, LV_OPA_COVER, ui_px(2));
    put_mid(g_layer, text, x + ui_px(14), y, h, w - ui_px(24), LV_TEXT_ALIGN_LEFT, g_f_xs,
            g_theme.fg, LV_LABEL_LONG_DOT);
    if(interactive)
        hit(x, y, x + w, y + h, [] {
            g_warning_sel = 0;
            g_modal_kind = Modal::Warning;
        });
}

static int content_top(const AppView &v) {
    return strip_kind(v) == Strip::None ? kTopBare : kTopStrip;
}

// ===========================================================================
// 实况页:一览 + 八项明细
// ===========================================================================

static void draw_hero(const AppView &v, int x, int y, int w, int h) {
    card(g_layer, x, y, w, h, ui_px(12));

    const bool live = v.has_cur && v.cur.current.valid;

    std::string glyph = "\xEE\x8C\xB4";   // weather-na,没数据时的占位
    std::string cond = live ? v.cur.current.text : "暂无数据";
    if(live && cond.empty()) cond = weather_text_cn(v.cur.current.code);
    const lv_color_t icon_c = live ? g_theme.fg : g_theme.muted;

    // 单栏整屏宽,横向摆三列:图标 / 温度 / 三行说明。温度给最大那支字。
    // 图标不给宽度(左对齐),让字形自己从 x 起排 —— 居中时这个宽字形的墨迹会往右
    // 甩出格子,贴着温度看起来像叠在一起(实测 168 号的墨迹宽 154 偏右 58)。
    lv_font_t *fi = g_f_icon_xl ? g_f_icon_xl : g_f_xs;
    if(live) glyph = weather_glyph(v.cur.current.code, night_now(v.cur));
    put(g_layer, glyph, x + ui_px(48), y + (h - line_h(fi)) / 2, 0, LV_TEXT_ALIGN_LEFT, fi,
        icon_c);

    lv_font_t *fn = g_f_num_xl ? g_f_num_xl : g_f_xs;
    const int tx = x + ui_px(260);
    put(g_layer, live ? fmt_temp(v.cur.current.temp) : "--", tx,
        y + (h - line_h(fn)) / 2, ui_px(330), LV_TEXT_ALIGN_LEFT, fn,
        live ? g_theme.fg : g_theme.muted);

    const int cx = x + ui_px(600);
    const int cw = w - ui_px(600) - ui_px(28);
    const int l1 = line_h(g_f_title);
    const int l2 = line_h(g_f_md);
    const int l3 = line_h(g_f_md);
    const int gap = ui_px(8);
    int cy = y + (h - (l1 + l2 + l3 + 2 * gap)) / 2;

    put(g_layer, cond, cx, cy, cw, LV_TEXT_ALIGN_LEFT, g_f_title,
        live ? g_theme.heading : g_theme.muted, LV_LABEL_LONG_DOT);
    cy += l1 + gap;

    if(live) {
        std::string hi = "—", lo = "—";
        if(!v.cur.daily.empty()) {
            hi = fmt_temp(v.cur.daily[0].tempMax);
            lo = fmt_temp(v.cur.daily[0].tempMin);
        }
        put(g_layer, "最高 " + hi + "   最低 " + lo, cx, cy, cw, LV_TEXT_ALIGN_LEFT, g_f_md,
            g_theme.fg, LV_LABEL_LONG_DOT);
        cy += l2 + gap;

        std::string feels = "体感 " + fmt_temp(v.cur.current.feelsLike);
        if(v.cur.current.humidity >= 0)
            feels += "   湿度 " + std::to_string(v.cur.current.humidity) + "%";
        put(g_layer, feels, cx, cy, cw, LV_TEXT_ALIGN_LEFT, g_f_md, g_theme.muted,
            LV_LABEL_LONG_DOT);
    }
}

// 八项明细:两列四行,标签在左、数值在右。单栏之后横向宽裕,不像早先四列那样把
// 「1005hPa」这种长值挤成一格。
static void draw_grid(const AppView &v, int x, int y, int w, int h) {
    const int gap = ui_px(12);
    const int cw = (w - gap) / 2;
    const int ch = (h - 3 * gap) / 4;

    static const char *const kNames[] = {"体感", "湿度",   "风",   "气压",
                                         "能见度", "云量", "降水", "紫外线"};
    std::string values[8];
    for(int i = 0; i < 8; ++i) values[i] = "—";

    if(v.has_cur && v.cur.current.valid) {
        const CurrentWeather &c = v.cur.current;
        values[0] = fmt_temp(c.feelsLike);
        if(c.humidity >= 0) values[1] = std::to_string(c.humidity) + "%";
        if(!c.windDir.empty()) values[2] = wind_dir_cn(c.windDir);
        if(c.windScale >= 0)
            values[2] += (values[2].empty() ? "" : " ") + wind_scale_cn(c.windScale);
        if(c.pressure > 0) values[3] = fmt_num(c.pressure) + c.pressureUnit;
        if(c.visibility > 0) values[4] = fmt_num(c.visibility) + c.visibilityUnit;
        if(c.cloud >= 0) values[5] = fmt_num(c.cloud) + "%";
        if(!c.precipUnit.empty()) values[6] = fmt_num(c.precip) + c.precipUnit;
        if(c.uvIndex >= 0) values[7] = fmt_num(c.uvIndex);
    }

    for(int i = 0; i < 8; ++i) {
        // 前四项在左列、后四项在右列,从上往下排 —— 读起来是「一列一列」的。
        const int cx = x + (i / 4) * (cw + gap);
        const int cy = y + (i % 4) * (ch + gap);
        card(g_layer, cx, cy, cw, ch, ui_px(10));
        put_mid(g_layer, kNames[i], cx + ui_px(20), cy, ch, ui_px(150), LV_TEXT_ALIGN_LEFT,
                g_f_sm, g_theme.muted);
        put_mid(g_layer, values[i], cx + cw - ui_px(260), cy, ch, ui_px(240),
                LV_TEXT_ALIGN_RIGHT, g_f_num_md, g_theme.fg, LV_LABEL_LONG_DOT);
    }
}

static void draw_page_now(const AppView &v, int top, int bottom) {
    const int hero_h = 236;
    draw_hero(v, SX(kMargin), SY(top), kContentW, ui_px(hero_h));
    const int gy = top + hero_h + 14;
    draw_grid(v, SX(kMargin), SY(gy), kContentW, ui_px(bottom - gy));
}

// ===========================================================================
// 空气页:空气质量 + 生活指数
// ===========================================================================

// 左半边一个大 AQI 数值 + 等级 + 首要污染物,右半边三条污染物小条。
static void draw_aqi(const AppView &v, int x, int y, int w, int h) {
    card(g_layer, x, y, w, h, ui_px(12));
    put(g_layer, "空气质量", x + ui_px(24), y + ui_px(20), 0, LV_TEXT_ALIGN_LEFT, g_f_sm,
        g_theme.muted);

    const bool ok = v.has_cur && v.cur.air.valid;
    const int aqi = ok ? v.cur.air.aqi : -1;
    const lv_color_t ac = ok ? lv_color_hex(aqi_color(aqi)) : g_theme.muted;

    lv_font_t *fn = g_f_num_lg ? g_f_num_lg : g_f_xs;
    put(g_layer, ok ? fmt_num(aqi) : "--", x + ui_px(24), y + ui_px(58), ui_px(210),
        LV_TEXT_ALIGN_LEFT, fn, ac);

    // 等级和首要污染物各自一行:挤成一行时「首要 PM2.5」会被 DOT 折成两行盖出卡片。
    const int lx = x + ui_px(250);
    const int lw = ui_px(160);
    put_mid(g_layer, ok ? aqi_category_cn(aqi) : "暂无数据", lx, y + ui_px(76), ui_px(52),
            lw, LV_TEXT_ALIGN_LEFT, g_f_title, ac, LV_LABEL_LONG_DOT);
    if(ok && !v.cur.air.primary.empty())
        put_mid(g_layer, "首要 " + v.cur.air.primary, lx, y + ui_px(132), ui_px(32), lw,
                LV_TEXT_ALIGN_LEFT, g_f_xs, g_theme.muted, LV_LABEL_LONG_DOT);

    if(!ok) return;

    // 右半边:三条污染物小条。刻度取的是国标「优」的上限。
    struct Row {
        const char *name;
        double value;
        double ceiling;
    };
    const Row rows[] = {
        {"PM2.5", v.cur.air.pm2p5, 75},
        {"PM10", v.cur.air.pm10, 150},
        {"O₃", v.cur.air.o3, 160},
    };
    const int rx = x + ui_px(430);
    const int row_h = ui_px(48);
    const int bar_h = ui_px(10);
    const int bar_x = rx + ui_px(220);
    const int bar_w = x + w - ui_px(24) - bar_x;
    int ry = y + (h - 3 * row_h) / 2;
    for(int i = 0; i < 3; ++i) {
        put_mid(g_layer, rows[i].name, rx, ry, row_h, ui_px(96), LV_TEXT_ALIGN_LEFT, g_f_sm,
                g_theme.muted);
        put_mid(g_layer, rows[i].value >= 0 ? fmt_num(rows[i].value) : "—", rx + ui_px(96),
                ry, row_h, ui_px(110), LV_TEXT_ALIGN_RIGHT, g_f_sm, g_theme.fg);
        const int by = ry + (row_h - bar_h) / 2;
        rect(g_layer, bar_x, by, bar_w, bar_h, theme_line(), LV_OPA_COVER, bar_h / 2);
        double frac = rows[i].value >= 0 ? rows[i].value / rows[i].ceiling : 0;
        if(frac > 1) frac = 1;
        const int fw = (int)(bar_w * frac);
        if(fw > 0) rect(g_layer, bar_x, by, fw, bar_h, ac, LV_OPA_COVER, bar_h / 2);
        ry += row_h;
    }
}

// 「运动指数」→「运动」。芯片里名称和等级上下两行,砍掉尾巴上的「指数」能少占一截。
static std::string short_index_name(const std::string &n) {
    static const char kSuffix[] = "指数";
    const size_t k = sizeof kSuffix - 1;
    if(n.size() > k && n.compare(n.size() - k, k, kSuffix) == 0) return n.substr(0, n.size() - k);
    return n;
}

static void draw_indices(const AppView &v, int x, int y, int w, int h, bool interactive) {
    static const std::vector<LifeIndex> kNone;
    const std::vector<LifeIndex> &idx = v.has_cur ? v.cur.indices : kNone;

    const int cols = 4;
    const int rows = 3;
    const int gap = ui_px(12);
    const int cw = (w - (cols - 1) * gap) / cols;
    const int ch = (h - (rows - 1) * gap) / rows;

    if(idx.empty()) {
        card(g_layer, x, y, w, h, ui_px(12));
        put_mid(g_layer, "暂无生活指数", x, y, h, w, LV_TEXT_ALIGN_CENTER, g_f_sm,
                g_theme.muted);
        return;
    }

    const int shown = std::min<int>((int)idx.size(), cols * rows);
    const int inner = cw - ui_px(28);
    const int l1 = line_h(g_f_title);
    const int l2 = line_h(g_f_sm);
    const int lg = ui_px(6);
    for(int i = 0; i < shown; ++i) {
        const int cx = x + (i % cols) * (cw + gap);
        const int cy = y + (i / cols) * (ch + gap);
        card(g_layer, cx, cy, cw, ch, ui_px(10));
        rect(g_layer, cx, cy, ui_px(4), ch, g_theme.accent, LV_OPA_COVER, ui_px(2));

        // 名称在上、等级在下,两行都 CLIP —— LVGL 的 DOT 是「折行再加省略号」,这点
        // 宽度里会把长等级折成两行盖出芯片。
        const int ty = cy + (ch - (l1 + lg + l2)) / 2;
        put(g_layer, short_index_name(idx[(size_t)i].name), cx + ui_px(18), ty, inner,
            LV_TEXT_ALIGN_LEFT, g_f_title, g_theme.fg, LV_LABEL_LONG_CLIP);
        put(g_layer, idx[(size_t)i].category, cx + ui_px(18), ty + l1 + lg, inner,
            LV_TEXT_ALIGN_LEFT, g_f_sm, g_theme.muted, LV_LABEL_LONG_CLIP);
        if(interactive)
            hit(cx, cy, cx + cw, cy + ch, [i] {
                g_index_sel = i;
                g_modal_kind = Modal::Index;
            });
    }
}

static void draw_page_air(const AppView &v, int top, int bottom, bool interactive) {
    const int aqi_h = 200;
    draw_aqi(v, SX(kMargin), SY(top), kContentW, ui_px(aqi_h));
    const int gy = top + aqi_h + 14;
    draw_indices(v, SX(kMargin), SY(gy), kContentW, ui_px(bottom - gy), interactive);
}

// ===========================================================================
// 逐小时页 / 未来页
// ===========================================================================

// 趋势线的点数组必须活得比 lv_line 对象长 —— lv_line_set_points 只存指针,不拷。
// 两行各要一份,不然第二行会把第一行的点覆盖掉。
static lv_point_precise_t g_trend[2][12];

// 一行 12 格。hour_row 是这份点数组的下标。
static void draw_hourly_row(const std::vector<HourlyForecast> &hs, int hour_row, int first,
                            int n, int x, int y, int w, int h) {
    card(g_layer, x, y, w, h, ui_px(12));
    if(n <= 0) return;

    const int pad = ui_px(10);
    const int sw = (w - 2 * pad) / 12;
    const int sx = x + pad;

    const int hour_y = y + ui_px(14);
    const int hour_h = ui_px(34);
    const int icon_y = y + ui_px(52);
    const int icon_h = ui_px(74);
    const int temp_y = y + ui_px(132);
    const int temp_h = ui_px(70);
    const int pop_y = y + ui_px(206);
    const int pop_h = ui_px(28);
    const int band_top = y + ui_px(242);
    const int band_h = h - ui_px(258);

    double lo = 1e9, hi = -1e9;
    for(int i = 0; i < n; ++i) {
        lo = std::min(lo, hs[(size_t)(first + i)].temp);
        hi = std::max(hi, hs[(size_t)(first + i)].temp);
    }
    if(hi <= lo) hi = lo + 1;

    lv_font_t *fi = g_f_icon_md ? g_f_icon_md : g_f_xs;
    const int show = std::min(n, 12);
    for(int i = 0; i < show; ++i) {
        const HourlyForecast &f = hs[(size_t)(first + i)];
        const int cx = sx + i * sw;
        // 「14时」而不是「14:00」—— 一格才 80 宽,冒号加两个零就顶出去了。
        put_mid(g_layer, iso_hour_short(f.time) + "时", cx, hour_y, hour_h, sw,
                LV_TEXT_ALIGN_CENTER, g_f_sm, g_theme.muted);
        put_mid(g_layer, weather_glyph(f.code, false), cx, icon_y, icon_h, sw,
                LV_TEXT_ALIGN_CENTER, fi, g_theme.fg);
        // 一格才 80 宽,"25°" 这种带度号的写法会跟邻格贴成一条;度号在这里是废话,
        // 去掉才能把字留大。
        put_mid(g_layer, fmt_num(f.temp), cx, temp_y, temp_h, sw, LV_TEXT_ALIGN_CENTER,
                g_f_num_md, g_theme.fg);
        if(f.pop >= 10)
            put_mid(g_layer, fmt_num(f.pop) + "%", cx, pop_y, pop_h, sw,
                    LV_TEXT_ALIGN_CENTER, g_f_xs, g_theme.accent);
    }

    // 温度趋势线。lv_line 的点是相对对象自身原点的,所以把对象摆在 (0,0)、点直接用
    // 屏幕坐标,省一次换算。
    if(show >= 2 && band_h > ui_px(16)) {
        for(int i = 0; i < show; ++i) {
            const double t = (hi - hs[(size_t)(first + i)].temp) / (hi - lo);
            g_trend[hour_row][i].x = (lv_value_precise_t)(sx + i * sw + sw / 2);
            g_trend[hour_row][i].y = (lv_value_precise_t)(band_top + ui_px(6) +
                                                          (int)(t * (band_h - ui_px(12))));
        }
        lv_obj_t *ln = lv_line_create(g_layer);
        lv_line_set_points(ln, g_trend[hour_row], (uint32_t)show);
        lv_obj_set_style_line_color(ln, g_theme.accent, 0);
        lv_obj_set_style_line_width(ln, ui_px(3), 0);
        lv_obj_set_style_line_rounded(ln, true, 0);
        lv_obj_set_pos(ln, 0, 0);
        lv_obj_remove_flag(ln, LV_OBJ_FLAG_SCROLLABLE);
    }
}

static void draw_page_hourly(const AppView &v, int top, int bottom) {
    static const std::vector<HourlyForecast> kNone;
    const std::vector<HourlyForecast> &hs = v.has_cur ? v.cur.hourly : kNone;
    const int gap = ui_px(14);
    const int rh = (bottom - top - gap) / 2;
    for(int r = 0; r < 2; ++r) {
        const int first = r * 12;
        const int n = std::min(12, (int)hs.size() - first);
        draw_hourly_row(hs, r, first, n, SX(kMargin), SY(top + r * (rh + gap)), kContentW,
                        ui_px(rh));
    }
}

static void draw_page_daily(const AppView &v, int top, int bottom) {
    static const std::vector<DailyForecast> kNone;
    const std::vector<DailyForecast> &ds = v.has_cur ? v.cur.daily : kNone;

    const int x = SX(kMargin);
    const int y = SY(top);
    const int w = kContentW;
    const int h = ui_px(bottom - top);
    card(g_layer, x, y, w, h, ui_px(12));

    if(ds.empty()) {
        put_mid(g_layer, "暂无数据", x, y, h, w, LV_TEXT_ALIGN_CENTER, g_f_sm,
                g_theme.muted);
        return;
    }

    const int n = (int)ds.size();
    const int pad = ui_px(18);
    const int rh = (h - 2 * pad) / n;

    double lo = 1e9, hi = -1e9;
    for(const DailyForecast &d : ds) {
        lo = std::min(lo, d.tempMin);
        hi = std::max(hi, d.tempMax);
    }
    if(hi <= lo) hi = lo + 1;

    const std::string today = today_iso();
    // 各列的左边界(相对卡片左沿)。最右边那条降水概率要留出 24 的边距,不然百分号
    // 会顶在卡片边上。
    const int day_x = ui_px(20);
    const int icon_x = ui_px(150);
    const int text_x = ui_px(224);
    const int min_x = ui_px(414);
    const int bar_x = ui_px(504);
    const int bar_w = ui_px(286);
    const int max_x = ui_px(800);
    const int pop_x = ui_px(890);
    const int bar_h = ui_px(10);
    const int l1 = line_h(g_f_title);
    const int l2 = line_h(g_f_xs);
    lv_font_t *fi = g_f_icon_sm ? g_f_icon_sm : g_f_xs;

    for(int i = 0; i < n; ++i) {
        const DailyForecast &d = ds[(size_t)i];
        const int ry = y + pad + i * rh;

        // 今天那一行用强调色,一眼能认出来。日期小字挂在名字下面。
        const bool is_today = d.date.size() >= 10 && d.date.substr(0, 10) == today;
        const int ty = ry + (rh - (l1 + l2)) / 2;
        put(g_layer, rel_day(d.date, today), x + day_x, ty, ui_px(124), LV_TEXT_ALIGN_LEFT,
            g_f_title, is_today ? g_theme.accent : g_theme.fg, LV_LABEL_LONG_DOT);
        put(g_layer, iso_date_md(d.date), x + day_x, ty + l1, ui_px(124), LV_TEXT_ALIGN_LEFT,
            g_f_xs, g_theme.muted, LV_LABEL_LONG_DOT);

        put_mid(g_layer, weather_glyph(d.code, false), x + icon_x, ry, rh, ui_px(64),
                LV_TEXT_ALIGN_CENTER, fi, g_theme.fg);
        put_mid(g_layer, d.text, x + text_x, ry, rh, ui_px(180), LV_TEXT_ALIGN_LEFT, g_f_sm,
                g_theme.muted, LV_LABEL_LONG_DOT);
        put_mid(g_layer, fmt_temp(d.tempMin), x + min_x, ry, rh, ui_px(80),
                LV_TEXT_ALIGN_RIGHT, g_f_md, g_theme.muted);

        // 温度条:这一天的 [最低,最高] 占整段 [lo,hi] 的哪一段。轨迹用分隔线色打底,
        // 填充按当天均温配色 —— 一眼看出哪几天冷、哪几天热。
        const int by = ry + (rh - bar_h) / 2;
        rect(g_layer, x + bar_x, by, bar_w, bar_h, theme_line(), LV_OPA_COVER, bar_h / 2);
        const double a = (d.tempMin - lo) / (hi - lo);
        const double b = (d.tempMax - lo) / (hi - lo);
        int fw = (int)((b - a) * bar_w);
        if(fw < bar_h) fw = bar_h;   // 温差小的那几天也别缩成一个点
        int fx = x + bar_x + (int)(a * bar_w);
        if(fx + fw > x + bar_x + bar_w) fx = x + bar_x + bar_w - fw;
        if(fx < x + bar_x) fx = x + bar_x;
        rect(g_layer, fx, by, fw, bar_h, temp_color((d.tempMin + d.tempMax) / 2),
             LV_OPA_COVER, bar_h / 2);

        put_mid(g_layer, fmt_temp(d.tempMax), x + max_x, ry, rh, ui_px(80),
                LV_TEXT_ALIGN_LEFT, g_f_md, g_theme.fg);
        if(d.pop >= 10)
            put_mid(g_layer, fmt_num(d.pop) + "%", x + pop_x, ry, rh, ui_px(62),
                    LV_TEXT_ALIGN_RIGHT, g_f_xs, g_theme.accent);

        if(i + 1 < n)
            rect(g_layer, x + pad, ry + rh, w - 2 * pad, ui_px(1), theme_line(),
                 (lv_opa_t)120);
    }
}

// ===========================================================================
// 底部翻页条
// ===========================================================================

// 左右两个箭头是按钮(可点),中间是本页的页名 + 页码。翻到头会绕回去。
static void draw_footer(bool interactive) {
    const int x = SX(kMargin);
    const int y = SY(kFooterY);
    const int w = kContentW;
    const int h = ui_px(kFooterH);
    card(g_layer, x, y, w, h, ui_px(10));

    const int btn = ui_px(150);
    put_mid(g_layer, "←", x, y, h, btn, LV_TEXT_ALIGN_CENTER, g_f_title, g_theme.heading);
    put_mid(g_layer, "→", x + w - btn, y, h, btn, LV_TEXT_ALIGN_CENTER, g_f_title,
            g_theme.heading);

    const std::string mid = std::string(kPageNames[(int)g_page]) + "   ·   " +
                            std::to_string((int)g_page + 1) + " / " +
                            std::to_string(kPageCount) + "   ·   左右键翻页";
    put_mid(g_layer, mid, x + btn, y, h, w - 2 * btn, LV_TEXT_ALIGN_CENTER, g_f_sm,
            g_theme.muted);

    if(interactive) {
        hit(x, y, x + btn, y + h, [] { page_step(-1); });
        hit(x + w - btn, y, x + w, y + h, [] { page_step(1); });
    }
}

// ===========================================================================
// 提示条 / 背光浮层
// ===========================================================================

static bool osd_active() { return g_osd_until != 0 && app_now_ms() < g_osd_until; }
static bool notice_active() { return g_notice_until != 0 && app_now_ms() < g_notice_until; }

static void draw_overlays() {
    if(notice_active() && !g_notice.empty()) {
        const int w = ui_px(380);
        const int h = ui_px(40);
        const int x = (screen_w() - w) / 2;
        const int y = screen_h() - ui_px(64);
        rect(g_modal, x, y, w, h, theme_card_hi(), LV_OPA_COVER, ui_px(10));
        put_mid(g_modal, g_notice, x + ui_px(14), y, h, w - ui_px(28), LV_TEXT_ALIGN_CENTER,
                g_f_sm, g_theme.fg);
    }

    if(g_osd) {
        lv_obj_delete(g_osd);
        g_osd = nullptr;
    }
    if(!osd_active()) return;

    const int w = ui_px(300);
    const int h = ui_px(52);
    const int x = (screen_w() - w) / 2;
    const int y = screen_h() - ui_px(120);
    g_osd = rect(g_modal, x, y, w, h, g_theme.bg, LV_OPA_COVER, ui_px(10));
    lv_obj_set_style_border_width(g_osd, ui_px(2), 0);
    lv_obj_set_style_border_color(g_osd, g_theme.fg, 0);

    const int pad = ui_px(14);
    const int pct = g_settings.backlight_percent();
    put_mid(g_osd, "背光", pad, 0, h, ui_px(120), LV_TEXT_ALIGN_LEFT, g_f_sm, g_theme.fg);
    put_mid(g_osd, std::to_string(pct) + "%", w - pad - ui_px(90), 0, h, ui_px(90),
            LV_TEXT_ALIGN_RIGHT, g_f_sm, g_theme.muted);

    const int bar_y = h - ui_px(16);
    const int bar_w = w - pad * 2;
    const int bar_h = ui_px(6);
    rect(g_osd, pad, bar_y, bar_w, bar_h, theme_line(), LV_OPA_COVER, bar_h / 2);
    int fw = bar_w * pct / 100;
    if(fw < bar_h) fw = bar_h;
    rect(g_osd, pad, bar_y, fw, bar_h, g_theme.accent, LV_OPA_COVER, bar_h / 2);
}

// ===========================================================================
// 浮层
// ===========================================================================

// 浮层底板。返回内容区左上角的屏幕坐标,顺带把底板矩形记下来给 ui_tap 判「点框外」。
static lv_obj_t *modal_panel(int w, int h, int *ox, int *oy) {
    // 先铺一层暗底,把底下的界面压下去 —— 也顺带接住浮层外的那一下点击。
    rect(g_modal, 0, 0, screen_w(), screen_h(), lv_color_black(), (lv_opa_t)110);
    const int x = (screen_w() - w) / 2;
    const int y = (screen_h() - h) / 2;
    lv_obj_t *p = rect(g_modal, x, y, w, h, g_theme.bg, LV_OPA_COVER, ui_px(10));
    lv_obj_set_style_border_width(p, ui_px(2), 0);
    lv_obj_set_style_border_color(p, g_theme.fg, 0);
    *ox = x;
    *oy = y;
    g_panel_x0 = x;
    g_panel_y0 = y;
    g_panel_x1 = x + w;
    g_panel_y1 = y + h;
    g_panel_valid = true;
    return p;
}

static void draw_search_modal(const AppView &v) {
    const int w = ui_px(600);
    const int h = ui_px(470);
    int px = 0, py = 0;
    lv_obj_t *p = modal_panel(w, h, &px, &py);
    const int pad = ui_px(16);
    const int title_h = line_h(g_f_title);

    put(p, "添加 / 删掉城市", pad, pad, 0, LV_TEXT_ALIGN_LEFT, g_f_title, g_theme.heading);
    put_mid(p, "现在:" + city_name(v), w - pad - ui_px(240), pad, title_h, ui_px(240),
            LV_TEXT_ALIGN_RIGHT, g_f_xs, g_theme.muted);

    // 输入行
    const int iy = pad + title_h + ui_px(12);
    const int ih = ui_px(40);
    rect(p, pad, iy, w - pad * 2, ih, theme_card(), LV_OPA_COVER, ui_px(6));
    if(v.search.query.empty())
        put_mid(p, "输入拼音或中文(如 quan / 泉州)", pad + ui_px(12), iy, ih,
                w - pad * 2 - ui_px(24), LV_TEXT_ALIGN_LEFT, g_f_sm, g_theme.muted,
                LV_LABEL_LONG_DOT);
    else
        put_mid(p, v.search.query + "▏", pad + ui_px(12), iy, ih, w - pad * 2 - ui_px(24),
                LV_TEXT_ALIGN_LEFT, g_f_sm, g_theme.fg, LV_LABEL_LONG_DOT);

    // 结果列表。末尾一行是「联网搜索」,只有敲了字才出现。
    const int ly = iy + ih + ui_px(10);
    const int geo_rows = v.search.query.empty() ? 0 : 1;
    const int total = (int)v.search.results.size() + geo_rows;
    const int foot = ui_px(32);
    const int rh = ui_px(38);
    int rows_fit = (h - ly - foot) / rh;
    if(rows_fit < 1) rows_fit = 1;
    int first = 0;
    if(v.search.sel >= rows_fit) first = v.search.sel - rows_fit + 1;
    if(first > total - rows_fit) first = std::max(0, total - rows_fit);

    for(int r = first; r < total && r - first < rows_fit; ++r) {
        const int ry = ly + (r - first) * rh;
        const bool sel = r == v.search.sel;
        const bool geo = geo_rows && r == (int)v.search.results.size();
        rect(p, pad, ry, w - pad * 2, rh, sel ? theme_card_hi() : theme_card(), LV_OPA_COVER,
             ui_px(6));
        if(sel) rect(p, pad, ry, ui_px(4), rh, g_theme.accent, LV_OPA_COVER, ui_px(2));

        std::string label;
        std::string right;
        if(geo) {
            label = v.search.busy ? "正在联网搜索「" + v.search.query + "」…"
                                  : "联网搜索「" + v.search.query + "」";
        } else {
            const City &c = v.search.results[(size_t)r];
            label = c.name;
            // 已经在列表里的标出来 —— 再选一次就是删掉它。
            for(const City &x : v.cities)
                if(x.name == c.name) {
                    right = "已添加 · 再按删掉";
                    break;
                }
            if(right.empty()) {
                char geo_pos[48];
                snprintf(geo_pos, sizeof geo_pos, "%.2f, %.2f", c.lat, c.lon);
                right = geo_pos;
            }
        }
        lv_color_t lc = g_theme.fg;
        if(geo && !sel) lc = g_theme.accent;
        if(!geo && right == "已添加 · 再按删掉") lc = g_theme.accent;
        put_mid(p, label, pad + ui_px(14), ry, rh, w - pad * 2 - ui_px(226), LV_TEXT_ALIGN_LEFT,
                g_f_sm, lc, LV_LABEL_LONG_DOT);
        // 右列要给 "已添加 · 再按删掉" 留够宽度,窄了就只剩省略号,看不出再按是删。
        put_mid(p, right, w - pad - ui_px(206), ry, rh, ui_px(200), LV_TEXT_ALIGN_RIGHT,
                g_f_xs, g_theme.muted, LV_LABEL_LONG_DOT);

        const int row_y = py + ry;
        const int row_x0 = px + pad;
        const int row_x1 = px + w - pad;
        const int row_y1 = row_y + rh;
        hit(row_x0, row_y, row_x1, row_y1, [r] {
            app_search_select(r);
            app_search_commit();
        });
    }

    const std::string hint = v.search.msg.empty()
                                 ? "↑↓ 选择 · Enter 添加 / 再按删掉 · Esc 关闭"
                                 : v.search.msg;
    put_mid(p, hint, pad, h - foot, ui_px(26), w - pad * 2, LV_TEXT_ALIGN_LEFT, g_f_xs,
            g_theme.muted, LV_LABEL_LONG_DOT);
}

static void draw_index_modal(const AppView &v) {
    if(!v.has_cur || v.cur.indices.empty()) {
        g_modal_kind = Modal::None;
        return;
    }
    const int n = (int)v.cur.indices.size();
    if(g_index_sel < 0) g_index_sel = 0;
    if(g_index_sel >= n) g_index_sel = n - 1;
    const LifeIndex &li = v.cur.indices[(size_t)g_index_sel];

    const int w = ui_px(620);
    const int h = ui_px(320);
    int px = 0, py = 0;
    lv_obj_t *p = modal_panel(w, h, &px, &py);
    (void)px;
    (void)py;
    const int pad = ui_px(18);
    const int h1 = line_h(g_f_num_lg);
    const int h2 = line_h(g_f_title);

    put(p, li.name, pad, pad, w - pad * 2 - ui_px(120), LV_TEXT_ALIGN_LEFT, g_f_num_lg,
        g_theme.heading);
    put_mid(p, std::to_string(g_index_sel + 1) + " / " + std::to_string(n),
            w - pad - ui_px(200), pad + ui_px(8), h1, ui_px(200), LV_TEXT_ALIGN_RIGHT, g_f_xs,
            g_theme.muted);

    put(p, li.category.empty() ? "暂无等级" : li.category, pad, pad + h1 + ui_px(6),
        w - pad * 2, LV_TEXT_ALIGN_LEFT, g_f_title, g_theme.accent);

    rect(p, pad, pad + h1 + h2 + ui_px(18), w - pad * 2, ui_px(1), theme_line());
    // 说明长短不一(有的就一句、有的三四句),定死高度让 DOT 收尾,别把浮层撑破。
    const int body_y = pad + h1 + h2 + ui_px(32);
    lv_obj_t *body = put(p, li.text.empty() ? "暂无说明" : li.text, pad, body_y, w - pad * 2,
                         LV_TEXT_ALIGN_LEFT, g_f_sm, g_theme.fg, LV_LABEL_LONG_DOT);
    lv_obj_set_height(body, std::max(line_h(g_f_sm), h - ui_px(34) - ui_px(12) - body_y));

    put(p, "Esc 关闭 · ←→ 看别的指数", pad, h - ui_px(34), w - pad * 2, LV_TEXT_ALIGN_LEFT,
        g_f_xs, g_theme.muted);
}

static void draw_warning_modal(const AppView &v) {
    if(!v.has_cur || v.cur.warnings.empty()) {
        g_modal_kind = Modal::None;
        return;
    }
    const int n = (int)v.cur.warnings.size();
    if(g_warning_sel < 0) g_warning_sel = 0;
    if(g_warning_sel >= n) g_warning_sel = n - 1;
    const WeatherWarning &wn = v.cur.warnings[(size_t)g_warning_sel];

    const int w = ui_px(700);
    const int pad = ui_px(18);
    const int h1 = line_h(g_f_title);
    const int h2 = line_h(g_f_xs);
    const lv_color_t c = lv_color_hex(warning_color(wn.color, wn.severity));

    const std::string title = wn.title.empty() ? wn.typeName : wn.title;
    // 右边要给 "2 / 3" 留位,但只有真有多条时留 —— 单条预警白白窄掉 120px,
    // 十七八字的标题正好差在这点宽度上折行。
    const int title_w = w - pad * 2 - (n > 1 ? ui_px(120) : 0);
    const int title_h = std::max(h1, wrapped_h(title, g_f_title, title_w));

    std::string meta = wn.sender;
    if(!wn.pubTime.empty()) {
        if(!meta.empty()) meta += "  ·  ";
        meta += friendly_time(wn.pubTime);
    }
    if(meta.empty()) meta = "和风天气";

    const int meta_y = pad + ui_px(12) + title_h + ui_px(6);
    const int rule_y = meta_y + h2 + ui_px(12);
    const int body_y = rule_y + ui_px(16);
    const int foot_h = ui_px(34) + pad;
    // 正文长度从十几字到几百字都有,按算出来的高度定死再让 DOT 收尾 —— 撑不破浮层。
    const int cap_h = screen_h() - ui_px(70);
    int body_h = wrapped_h(wn.text, g_f_sm, w - pad * 2);
    if(body_y + body_h + foot_h > cap_h) body_h = cap_h - body_y - foot_h;
    if(body_h < line_h(g_f_sm)) body_h = line_h(g_f_sm);

    const int h = body_y + body_h + foot_h;
    int px = 0, py = 0;
    lv_obj_t *p = modal_panel(w, h, &px, &py);
    (void)px;
    (void)py;

    rect(p, pad, pad, w - pad * 2, ui_px(4), c, LV_OPA_COVER, ui_px(2));
    put(p, title, pad, pad + ui_px(12), title_w, LV_TEXT_ALIGN_LEFT, g_f_title, c,
        LV_LABEL_LONG_WRAP);
    if(n > 1)
        put_mid(p, std::to_string(g_warning_sel + 1) + " / " + std::to_string(n),
                w - pad - ui_px(200), pad + ui_px(14), h1, ui_px(200), LV_TEXT_ALIGN_RIGHT,
                g_f_xs, g_theme.muted);

    put(p, meta, pad, meta_y, w - pad * 2, LV_TEXT_ALIGN_LEFT, g_f_xs, g_theme.muted,
        LV_LABEL_LONG_DOT);

    rect(p, pad, rule_y, w - pad * 2, ui_px(1), theme_line());
    lv_obj_t *body = put(p, wn.text, pad, body_y, w - pad * 2, LV_TEXT_ALIGN_LEFT, g_f_sm,
                         g_theme.fg, LV_LABEL_LONG_DOT);
    lv_obj_set_height(body, body_h);

    put(p, n > 1 ? "Esc 关闭 · ←→ 翻下一条预警" : "Esc 关闭", pad,
        h - pad - line_h(g_f_xs), w - pad * 2, LV_TEXT_ALIGN_LEFT, g_f_xs, g_theme.muted);
}

static void draw_help_modal() {
    // 键名一列、说明一列,分两栏摆 —— 键名有全角有半角,靠空格对不齐。
    // 注意:设备字体里没有 △ ⬠ ✕ 这几个字形(实测 cmap 里查不到),写出来是一片
    // 豆腐,所以按键一律用名字称呼。
    //
    // 说明列一律单行 DOT:宽度不够就省略号收尾,绝不能折行 —— 折了会压到下一行上
    // (第一行 "翻页(实况 / 逐小时 / 未来 / 空气)" 就这么糊过 "换城市")。
    struct Row {
        const char *key;
        const char *act;
    };
    static const Row kRows[] = {
        {"← →", "翻页:实况 / 逐小时 / 未来 / 空气"},
        {"↑ ↓", "换城市"},
        {"1 - 4", "直接跳到第 N 页"},
        {"c / 放大镜键", "城市搜索(加城市 / 删城市)"},
        {"r", "立刻刷新"},
        {"? / h", "这份说明"},
        {"背光键", "调整背光"},
        {"退出键", "回到启动器(重启 / 关机在启动器里)"},
    };
    constexpr int kRowCount = (int)(sizeof kRows / sizeof kRows[0]);

    const int w = ui_px(780);
    const int pad = ui_px(20);
    const int row_gap = ui_px(4);
    const int h1 = line_h(g_f_title);
    const int hs = line_h(g_f_sm);
    // 高度由内容算出来,不写死 —— 字号一调 ui_px() 全变,写死的盒高必然对不上。
    const int content_h = pad + h1 + ui_px(10) + ui_px(1) + ui_px(22) +
                          kRowCount * (hs + row_gap) + ui_px(6) + hs + ui_px(6) + hs +
                          ui_px(4) + hs + ui_px(16) + line_h(g_f_xs) + pad;
    const int h = std::min(content_h, screen_h() - ui_px(40));

    int px = 0, py = 0;
    lv_obj_t *p = modal_panel(w, h, &px, &py);
    (void)px;
    (void)py;

    put(p, "天气 · 操作说明", pad, pad, 0, LV_TEXT_ALIGN_LEFT, g_f_title, g_theme.heading);
    rect(p, pad, pad + h1 + ui_px(10), w - pad * 2, ui_px(1), theme_line());

    const int key_w = ui_px(230);
    const int act_x = pad + key_w + ui_px(14);
    const int act_w = w - pad - act_x;
    int yy = pad + h1 + ui_px(22);
    for(const Row &row : kRows) {
        put(p, row.key, pad, yy, key_w, LV_TEXT_ALIGN_LEFT, g_f_sm, g_theme.accent,
            LV_LABEL_LONG_DOT);
        put(p, row.act, act_x, yy, act_w, LV_TEXT_ALIGN_LEFT, g_f_sm, g_theme.fg,
            LV_LABEL_LONG_DOT);
        yy += hs + row_gap;
    }

    yy += ui_px(6);
    put(p, "触摸", pad, yy, w - pad * 2, LV_TEXT_ALIGN_LEFT, g_f_sm, g_theme.accent,
        LV_LABEL_LONG_DOT);
    yy += hs + ui_px(6);
    put(p, "点底部两侧箭头翻页;点城市名开搜索;", pad, yy, w - pad * 2, LV_TEXT_ALIGN_LEFT,
        g_f_sm, g_theme.fg, LV_LABEL_LONG_DOT);
    yy += hs + ui_px(4);
    put(p, "点生活指数看详情;点预警条看全文。", pad, yy, w - pad * 2, LV_TEXT_ALIGN_LEFT,
        g_f_sm, g_theme.fg, LV_LABEL_LONG_DOT);

    put(p, "Esc 关闭", pad, h - pad - line_h(g_f_xs), w - pad * 2, LV_TEXT_ALIGN_LEFT,
        g_f_xs, g_theme.muted);
}

static void draw_modal(const AppView &v) {
    switch(g_modal_kind) {
    case Modal::Search: draw_search_modal(v); break;
    case Modal::Index: draw_index_modal(v); break;
    case Modal::Warning: draw_warning_modal(v); break;
    case Modal::Help: draw_help_modal(); break;
    case Modal::None: break;
    }
}

// ===========================================================================
// 整片重绘
// ===========================================================================

static void render() {
    const AppView v = app_view();

    g_oy = (screen_h() - ui_px(kDesignH)) / 2;
    if(g_oy < 0) g_oy = 0;
    g_ox = (screen_w() - kDesignW) / 2;
    if(g_ox < 0) g_ox = 0;

    lv_obj_clean(g_layer);
    lv_obj_clean(g_modal);
    g_hits.clear();
    g_panel_valid = false;

    // 根对象留着不删,背景色跟着主题走 —— 主题从暗换到亮时,卡片以外的区域也得换。
    if(g_root) {
        lv_obj_set_style_bg_color(g_root, g_theme.bg, 0);
        lv_obj_set_style_bg_opa(g_root, LV_OPA_COVER, 0);
    }

    const Strip sk = strip_kind(v);
    const bool interactive = g_modal_kind == Modal::None;
    g_hits_on = interactive;

    draw_header(v, interactive);
    draw_strip(v, sk, interactive);

    const int top = content_top(v);
    switch(g_page) {
    case Page::Now: draw_page_now(v, top, kBottom); break;
    case Page::Hourly: draw_page_hourly(v, top, kBottom); break;
    case Page::Daily: draw_page_daily(v, top, kBottom); break;
    case Page::Air: draw_page_air(v, top, kBottom, interactive); break;
    }

    draw_footer(interactive);

    if(g_modal_kind != Modal::None) {
        // 浮层压在上面:主界面登记的命中全部作废,只留浮层自己的。
        g_hits.clear();
        g_hits_on = true;
        draw_modal(v);
    }
    g_hits_on = true;

    draw_overlays();

    g_last_rev = app_revision();
    g_last_osd = osd_active();
    g_last_notice = notice_active();
    g_dirty = false;
    tm lt{};
    const time_t now = time(nullptr);
    localtime_r(&now, &lt);
    g_last_hhmm = lt.tm_hour * 60 + lt.tm_min;
}

// ===========================================================================
// 背光
// ===========================================================================

static void backlight_step(int dir) {
    static const int kLevels[] = {5, 10, 20, 30, 40, 50, 60, 70, 80, 90, 100};
    constexpr int n = (int)(sizeof kLevels / sizeof kLevels[0]);
    int cur = g_settings.backlight_percent();
    if(cur <= 0) cur = backlight_current_percent();
    if(cur <= 0) cur = 100;
    int best = 0;
    for(int i = 0; i < n; ++i)
        if(std::abs(kLevels[i] - cur) < std::abs(kLevels[best] - cur)) best = i;
    best += dir;
    if(best < 0) best = 0;
    if(best >= n) best = n - 1;
    if(g_settings.backlight_percent() != kLevels[best]) {
        g_settings.set("backlight", std::to_string(kLevels[best]));
        backlight_set_percent(kLevels[best]);
    }
    g_osd_until = app_now_ms() + 1600;
}

// ===========================================================================
// 按键
// ===========================================================================

static void close_modal() {
    if(g_modal_kind == Modal::Search) app_search_close();
    g_modal_kind = Modal::None;
}

// 返回 true = 这个键被浮层吃掉了。浮层开着时,没被认领的键也一律吞掉,免得漏到
// 底下的主界面上。
static bool modal_key(int key) {
    switch(g_modal_kind) {
    case Modal::Search:
        if(key == 27) {
            app_search_close();
            g_modal_kind = Modal::None;
        } else if(key == '\n' || key == '\r' || key == KEY_CTRL_ENTER) {
            app_search_commit();
        } else if(key == KEY_UP) {
            app_search_move(-1);
        } else if(key == KEY_DOWN) {
            app_search_move(1);
        } else if(key == 8 || key == 127) {
            app_search_backspace();
        } else if(key >= 0x20 && key <= 0x7E) {
            app_search_input(key);
        }
        return true;

    case Modal::Index: {
        const AppView v = app_view();
        const int n = v.has_cur ? (int)v.cur.indices.size() : 0;
        if(key == 27 || key == '\n' || key == '\r' || n <= 0) {
            g_modal_kind = Modal::None;
            return true;
        }
        if(key == KEY_LEFT || key == KEY_UP || key == KEY_PAGE_UP)
            g_index_sel = ((g_index_sel - 1) % n + n) % n;
        else if(key == KEY_RIGHT || key == KEY_DOWN || key == KEY_PAGE_DOWN)
            g_index_sel = (g_index_sel + 1) % n;
        return true;
    }

    case Modal::Warning: {
        const AppView v = app_view();
        const int n = v.has_cur ? (int)v.cur.warnings.size() : 0;
        if(key == 27 || key == '\n' || key == '\r' || n <= 0) {
            g_modal_kind = Modal::None;
            return true;
        }
        if(key == KEY_LEFT || key == KEY_UP || key == KEY_PAGE_UP)
            g_warning_sel = ((g_warning_sel - 1) % n + n) % n;
        else if(key == KEY_RIGHT || key == KEY_DOWN || key == KEY_PAGE_DOWN)
            g_warning_sel = (g_warning_sel + 1) % n;
        return true;
    }

    case Modal::Help:
        if(key == 27 || key == '\n' || key == '\r' || key == '?' || key == 'h') {
            g_modal_kind = Modal::None;
        }
        return true;

    case Modal::None: break;
    }
    return false;
}

// 小智语音浮层。挂 g_root 上、g_layer 底下那层不动(z-order 不变),所以不用像
// reader/dict 那样画完抬一次。下沿钉在设计稿底边 —— 内容整体居中(g_oy),浮层也得
// 跟着落在那一块里,不然大字号下会掉到信箱黑边里去。
static voice_overlay::Style weather_voice_style() {
    voice_overlay::Style st;
    st.root = g_root;
    st.font = g_f_sm;
    st.bg = g_theme.bg;
    st.fg = g_theme.fg;
    st.muted = g_theme.muted;
    st.screen_w = screen_w();
    st.screen_h = screen_h();
    st.bottom = g_oy + ui_px(kDesignH);
    st.px = ui_px;
    st.blocked = [] { return g_modal_kind != Modal::None; };
    return st;
}

bool ui_key(int key) {
    if(voice_overlay::handle_key(key)) return true;
    g_dirty = true;   // 按键几乎总会改到界面状态,统一立个重绘标志,别逐个 case 记
    // △ 是唯一的退出路径:存不了的东西没有,直接回启动器。
    if(key == KEY_BACK_TO_LAUNCHER) {
        g_should_quit = true;
        return true;
    }
    // 电源菜单不在这边做:重启/关机归启动器管,app 里再抄一份是重复的(用退出键
    // 退回启动器,在那儿操作)。这里只是把键吞掉,别让它漏到下面的翻页逻辑上。
    if(key == KEY_POWER) return true;
    if(key == KEY_BACKLIGHT_UP || key == KEY_BACKLIGHT_DOWN) {
        backlight_step(key == KEY_BACKLIGHT_UP ? 1 : -1);
        return true;
    }
    if(key == KEY_REFRESH) {
        app_refresh(true);
        set_notice("正在刷新…");
        return true;
    }

    if(g_modal_kind != Modal::None) return modal_key(key);

    if(key == 27) return true;   // Esc 不是退出键,别让它漏到别处去

    switch(key) {
    case KEY_LEFT:
    case KEY_PAGE_UP:
        page_step(-1);
        return true;
    case KEY_RIGHT:
    case KEY_PAGE_DOWN:
        page_step(1);
        return true;
    case KEY_UP:
        app_switch_city(-1);
        return true;
    case KEY_DOWN:
        app_switch_city(1);
        return true;
    case KEY_SEARCH:
        g_modal_kind = Modal::Search;
        app_search_open();
        return true;
    case KEY_HELP:
        g_modal_kind = Modal::Help;
        return true;
    default:
        break;
    }

    // 数字键直接跳页。
    if(key >= '1' && key <= '1' + kPageCount - 1) {
        g_page = (Page)(key - '1');
        return true;
    }

    if(key == 'c' || key == 'C' || key == '/' || key == 'g' || key == 'G') {
        g_modal_kind = Modal::Search;
        app_search_open();
        return true;
    }
    if(key == 'r' || key == 'R') {
        app_refresh(true);
        set_notice("正在刷新…");
        return true;
    }
    if(key == '?' || key == 'h' || key == 'H') {
        g_modal_kind = Modal::Help;
        return true;
    }
    return false;
}

// ===========================================================================
// 触摸
// ===========================================================================

void ui_tap(int x, int y) {
    g_dirty = true;
    if(dispatch_hit(x, y)) return;
    if(g_modal_kind == Modal::None) return;
    // 浮层开着:点底板里面(哪怕落在文字上)什么都不做,点到外面才算取消。
    if(g_panel_valid && x >= g_panel_x0 && x < g_panel_x1 && y >= g_panel_y0 &&
       y < g_panel_y1)
        return;
    close_modal();
}

// ===========================================================================
// 对外入口
// ===========================================================================

void ui_create() {
    theme_reload();
    reload_fonts();

    // 根对象留着不重建:整片背景色挂在它身上,内容层每帧删了重来。
    g_root = lv_screen_active();
    lv_obj_remove_style_all(g_root);
    lv_obj_set_size(g_root, screen_w(), screen_h());
    lv_obj_set_style_bg_color(g_root, g_theme.bg, 0);
    lv_obj_set_style_bg_opa(g_root, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(g_root, 0, 0);
    lv_obj_remove_flag(g_root, LV_OBJ_FLAG_SCROLLABLE);

    g_layer = lv_obj_create(g_root);
    lv_obj_remove_style_all(g_layer);
    lv_obj_set_pos(g_layer, 0, 0);
    lv_obj_set_size(g_layer, screen_w(), screen_h());
    lv_obj_set_style_pad_all(g_layer, 0, 0);
    lv_obj_remove_flag(g_layer, LV_OBJ_FLAG_SCROLLABLE);
    // 必须留一个能吃点击的满屏对象:LVGL 只在「松手时底下有可点控件」时才把 CLICKED
    // 派给 indev,不然点空白处我们什么都收不到(见 lv_indev.c 的 indev_proc_release)。
    lv_obj_add_flag(g_layer, LV_OBJ_FLAG_CLICKABLE);

    g_modal = lv_obj_create(g_root);
    lv_obj_remove_style_all(g_modal);
    lv_obj_set_pos(g_modal, 0, 0);
    lv_obj_set_size(g_modal, screen_w(), screen_h());
    lv_obj_set_style_pad_all(g_modal, 0, 0);
    lv_obj_remove_flag(g_modal, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(g_modal, LV_OBJ_FLAG_CLICKABLE);

    render();
}

void ui_reload_font() {
    theme_reload();
    reload_fonts();
    render();
}

void ui_tick() {
    voice_overlay::tick(weather_voice_style());
    const bool osd = osd_active();
    const bool notice = notice_active();
    tm lt{};
    const time_t now = time(nullptr);
    localtime_r(&now, &lt);
    const int hhmm = lt.tm_hour * 60 + lt.tm_min;

    // 后台取数改过状态、界面自己动过、浮层里的倒计时到点、或者顶栏的分钟数翻了一格,
    // 才需要重画。
    if(!g_dirty && app_revision() == g_last_rev && osd == g_last_osd &&
       notice == g_last_notice && hhmm == g_last_hhmm)
        return;
    render();
}

bool ui_should_quit() { return g_should_quit; }

// ===========================================================================
// linux_input.cpp 要的那几个符号
// ===========================================================================

extern "C" void app_ui_handle_key(int key) { ui_key(key); }

extern "C" void app_ui_request_quit() {
    // Ctrl+Q。和 △ 同一条路:回启动器。
    g_should_quit = true;
}

extern "C" bool app_ui_is_main_screen() { return g_modal_kind == Modal::None; }

extern "C" bool app_ui_voice_hold_begin() { return false; }   // 天气不做语音

extern "C" void app_ui_voice_hold_end() {}
