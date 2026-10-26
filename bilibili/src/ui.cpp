// 界面层:1024×768 横向版面。
//
// 版式和配色沿用上游 C1Max-Apps/bilibili(热门/搜索/本机收藏/观看记录 四栏 + 详情 +
// 播放),但按 2.4 倍的屏面积重排:上游 800×340 一排三张卡,这里 1024×768 排成
// 三列两行 = 每页 6 张;去掉了上游的竖屏模式和 L 键旋转。
//
// 控件是常驻的:结构(页/卡片/详情/二维码)变了才 lv_obj_clean 重建,播放位置、
// 暂停、控件显隐只走 render_live 的增量更新 —— 播放页那块 canvas 每帧都在换数据,
// 整片重建的开销受不了。
#include "ui.h"

#include "app.h"
#include "backlight.h"
#include "typix_ime.h"
#include "font_manager.h"
#include "ime_bar.h"
#include "key_codes.h"
#include "linux_volume.h"
#include "settings.h"
#include "text_utils.h"
#include "theme.h"
#include "typix_voice.h"
#include "voice_hold.h"
#include "voice_overlay.h"

#include <lvgl.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <functional>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

// ===========================================================================
// 版面常量与缩放
// ===========================================================================
// 版面数字是照界面字号 34(settings 里 ui_font_size 的默认值)量出来的,字号一改
// 一律过 px() 按同比例换算 —— 和 pjournal/GTD 同一条规矩(见 pjournal-lvgl-ui-scaling-rule)。
static constexpr int kRefFont = 34;

int px(int v) {
    if(v == 0) return 0;
    const int n = v * g_settings.ui_font_size();
    return (n + kRefFont / 2) / kRefFont;
}

int screen_w() {
    lv_display_t *d = lv_display_get_default();
    return d ? lv_display_get_horizontal_resolution(d) : 1024;
}

int screen_h() {
    lv_display_t *d = lv_display_get_default();
    return d ? lv_display_get_vertical_resolution(d) : 768;
}

// ---- 配色 -------------------------------------------------------------------
// 底色跟随共用主题(settings 里的 theme),品牌粉固定用 B 站的 #fb7299 —— 那是这个
// app 的身份,不跟着主题走。

static uint32_t C_bg = 0x0e1018, C_surface = 0x181b28, C_line = 0x2b3043;
static uint32_t C_ink = 0xf5f5fa, C_muted = 0xaeb5c9, C_pink = 0xfb7299, C_dim = 0x272238;

void apply_palette() {
    theme_reload();
    const ThemeDef &t = theme_current();
    C_bg = t.bg;
    C_ink = t.fg;
    C_muted = t.muted;
    C_surface = lv_color_to_u32(theme_card());
    C_line = lv_color_to_u32(theme_line());
    C_dim = lv_color_to_u32(color_mix(g_theme.bg, g_theme.fg, 9));
}

// ===========================================================================
// 控件原语
// ===========================================================================

// 字体对象在 load_fonts() 里填,但 button() 造 label 时要用,所以先声明。
lv_font_t *g_ui_font = nullptr;
lv_font_t *g_font_big = nullptr;
lv_font_t *g_font_small = nullptr;
lv_font_t *g_ime_font = nullptr;

struct Tap {
    std::function<void()> fn;
};

void tap_event(lv_event_t *e) {
    auto *t = static_cast<Tap *>(lv_obj_get_user_data(lv_event_get_target_obj(e)));
    if(t && t->fn) t->fn();
}

void tap_free(lv_event_t *e) {
    lv_obj_t *obj = lv_event_get_target_obj(e);
    delete static_cast<Tap *>(lv_obj_get_user_data(obj));
    lv_obj_set_user_data(obj, nullptr);
}

lv_obj_t *box(lv_obj_t *parent, int x, int y, int w, int h, uint32_t color, int radius,
              int border = 0, uint32_t border_color = 0) {
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(o, radius, 0);
    if(border > 0) {
        lv_obj_set_style_border_width(o, border, 0);
        lv_obj_set_style_border_color(o, lv_color_hex(border_color), 0);
    }
    return o;
}

lv_obj_t *label(lv_obj_t *parent, const std::string &text, int x, int y, int w, int h,
                uint32_t color, lv_font_t *font = nullptr, lv_label_long_mode_t mode = LV_LABEL_LONG_CLIP) {
    lv_obj_t *o = lv_label_create(parent);
    lv_label_set_text(o, text.c_str());
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_label_set_long_mode(o, mode);
    lv_obj_set_style_text_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_text_letter_space(o, 0, 0);
    lv_obj_set_style_text_line_space(o, 0, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    if(font) lv_obj_set_style_text_font(o, font, 0);
    return o;
}

// primary=粉底,active=粉描边。fn 为空就是个纯装饰框。
lv_obj_t *button(lv_obj_t *parent, const std::string &text, int x, int y, int w, int h,
                 std::function<void()> fn, bool primary = false, bool active = false,
                 lv_font_t *font = nullptr) {
    const uint32_t bg = primary ? C_pink : C_surface;
    lv_obj_t *o = box(parent, x, y, w, h, bg, px(8), active ? px(2) : 0, C_pink);
    if(!fn) return o;
    lv_obj_add_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(o, color_mix(primary ? g_theme.accent : theme_card(), g_theme.fg, 18),
                              LV_STATE_PRESSED);
    lv_obj_set_user_data(o, new Tap{std::move(fn)});
    lv_obj_add_event_cb(o, tap_event, LV_EVENT_CLICKED, nullptr);
    lv_obj_add_event_cb(o, tap_free, LV_EVENT_DELETE, nullptr);
    lv_obj_t *t = label(o, text, px(8), (h - lv_font_get_line_height(font ? font : g_ui_font)) / 2,
                        w - px(16), h, primary ? 0x14121b : C_ink, font ? font : g_ui_font);
    lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
    return o;
}

// ===========================================================================
// 字体
// ===========================================================================

std::string ui_font_path() {
    // 和天气/GTD 一样读共用设置里的界面字体(~/.pjournal-lvgl/settings)。
    std::string p = g_settings.font_file();
    if(p.empty() || access(p.c_str(), R_OK) != 0 || !g_fonts.supports_cjk(p))
        p = g_fonts.default_font_path();
    return p;
}

void load_fonts() {
    std::string path = ui_font_path();
    if(!g_fonts.supports_cjk(path)) path = g_fonts.default_font_path();
    g_ui_font = g_fonts.load(path, g_settings.ui_font_size());
    g_font_big = g_fonts.load(path, g_settings.ui_font_size() * 3 / 2);
    g_font_small = g_fonts.load(path, g_settings.ui_font_size() * 5 / 6);
    g_ime_font = g_fonts.load(path, g_settings.ime_font_size());
    ime_bar_set_font(g_ime_font);
}

// ===========================================================================
// 界面状态
// ===========================================================================

lv_obj_t *g_root = nullptr;
lv_obj_t *g_field = nullptr;        // 搜索框(只在搜索页存在)
std::string g_edit;                 // 搜索框里正在编辑的串(换页不丢)
bool g_search_focus = false;
lv_obj_t *g_footer = nullptr;
std::atomic<bool> g_should_quit{false};

unsigned long long g_epoch = 0, g_rev = 0;
bool g_dirty = true;

// 播放页那几个每帧要更新的控件
lv_obj_t *g_v_canvas = nullptr;
lv_obj_t *g_v_top = nullptr, *g_v_bar = nullptr, *g_v_loading = nullptr;
lv_obj_t *g_v_progress = nullptr, *g_v_time = nullptr, *g_v_state = nullptr;
lv_obj_t *g_v_pause = nullptr, *g_v_fit = nullptr;
uint32_t g_v_serial = 0;
int g_v_vw = 0, g_v_vh = 0;
bool g_v_dragging = false;

// 背光 / 音量浮层
char g_osd_kind = 0;      // 'b' 背光 / 'v' 音量
uint32_t g_osd_until = 0;
lv_obj_t *g_osd = nullptr;

uint32_t tick_ms() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint32_t(ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL);
}

void render();
void render_live();
voice_overlay::Style bil_voice_style();

// 整片重建前把根对象的子对象全丢掉,顺手把指针清空 —— 不clear干净,下一次渲染
// 就是在解引用已释放的对象。
void clear_root() {
    lv_obj_clean(g_root);
    g_field = nullptr;
    g_footer = nullptr;
    g_v_canvas = g_v_top = g_v_bar = g_v_loading = nullptr;
    g_v_progress = g_v_time = g_v_state = g_v_pause = g_v_fit = nullptr;
    g_osd = nullptr;
    g_v_serial = 0;
    ime_bar_reset();
}

void mark_dirty() {
    g_dirty = true;
    g_rev++;   // 界面自己改的东西也让它重画一遍
}

// ===========================================================================
// 浮层:背光 / 音量
// ===========================================================================

void draw_osd() {
    if(!g_osd_kind) return;
    const bool bl = g_osd_kind == 'b';
    const int pct = bl ? (g_settings.backlight_percent() > 0 ? g_settings.backlight_percent()
                                                            : backlight_current_percent())
                       : volume_percent_get();
    const int w = px(320), h = px(76);
    const int x = (screen_w() - w) / 2;
    const int y = screen_h() - h - px(28);
    g_osd = box(g_root, x, y, w, h, C_bg, px(10), px(2), C_line);
    lv_obj_set_style_bg_opa(g_osd, LV_OPA_90, 0);
    label(g_osd, bl ? "背光" : "音量", px(14), px(10), w - px(28), px(28), C_ink, g_font_small);
    lv_obj_t *pc = label(g_osd, std::to_string(pct < 0 ? 0 : pct) + "%", px(14), px(10),
                         w - px(28), px(28), C_muted, g_font_small);
    lv_obj_set_style_text_align(pc, LV_TEXT_ALIGN_RIGHT, 0);
    const int bar_w = w - px(28) - 8, bar_h = px(14);
    box(g_osd, px(14) - 4, px(10) + px(28) + px(6) - 4, bar_w + 8, bar_h + 8, C_line, px(4));
    const int fill = std::max(1, bar_w * std::clamp(pct, 0, 100) / 100);
    box(g_osd, px(14) - 4, px(10) + px(28) + px(6) - 4, fill, bar_h, C_pink, px(4));
    lv_obj_move_foreground(g_osd);
}

// ===========================================================================
// 骨架:顶部标题行 + 横向 tab 条 + 底部状态行
// ===========================================================================
// 分类原先是竖着的一栏,在 1024×768 上白占约 200px 宽,而竖向本来就紧(设备字号 42
// 时整个版面按 px() 放大 1.235 倍,更挤)。改成顶部一行横铺,宽度全让给卡片网格。
//
// 所有几何都从 screen_w()/screen_h() 现推,不再写死坐标 —— 字号或分辨率一变,
// 网格自己重排,不会再顶出屏幕(见 pjournal-lvgl-ui-scaling-rule)。

constexpr int kTabCount = 4;

int tab_y() { return px(52); }
int tab_h() { return px(44); }
int tab_gap() { return px(10); }
int tab_w() {
    return (screen_w() - 2 * px(10) - (kTabCount - 1) * tab_gap()) / kTabCount;
}
int tab_x(int i) { return px(10) + i * (tab_w() + tab_gap()); }

// 网格顶 / 底:上面让开 tab 条,下面让开状态行。卡片高度由这块余量除行数得来。
int content_top() { return tab_y() + tab_h() + px(8); }
int bar_y() { return screen_h() - px(46); }
int grid_bottom() { return bar_y() - px(8); }

int card_gap() { return px(10); }
int card_w() { return (screen_w() - 2 * px(10) - (kCols - 1) * card_gap()) / kCols; }
int card_h(int top) { return (grid_bottom() - top - (kRows - 1) * card_gap()) / kRows; }
int card_x(int slot) { return px(10) + (slot % kCols) * (card_w() + card_gap()); }
int card_y(int slot, int top) { return top + (slot / kCols) * (card_h(top) + card_gap()); }

const char *category_name(Page p) {
    switch(p) {
    case Page::Home: return "热门";
    case Page::Search: return "搜索";
    case Page::Saved: return "本机收藏";
    case Page::History: return "观看记录";
    case Page::Account: return "账号";
    default: return "";
    }
}

void build_chrome(const AppView &v) {
    label(g_root, "bilibili", px(16), px(2), px(220), px(44), C_pink, g_font_big);
    button(g_root, v.account_name + " · 账号", screen_w() - px(196), px(4), px(180), px(40),
           [] { app_navigate(Page::Account); }, false, v.page == Page::Account, g_font_small);

    static const Page kTabs[kTabCount] = {Page::Home, Page::Search, Page::Saved, Page::History};
    for(int i = 0; i < kTabCount; i++) {
        const Page p = kTabs[i];
        button(g_root, category_name(p), tab_x(i), tab_y(), tab_w(), tab_h(), [p] { app_navigate(p); },
               false, v.page == p, g_font_small);
    }

    // 只有热门/搜索页的底栏右端被翻页控件占了,别的页把整宽都给状态文字。
    const bool paged = v.page == Page::Home || v.page == Page::Search;
    g_footer = label(g_root, v.status, px(14), bar_y() + px(7),
                     screen_w() - (paged ? px(380) : px(28)), px(26), C_muted, g_font_small);
}

// ===========================================================================
// 列表页(热门 / 搜索 / 本机收藏 / 观看记录)
// ===========================================================================

void build_card(const AppView &v, int slot, int top) {
    const Card &c = v.cards[(size_t)(v.offset + slot)];
    const int cw = card_w(), ch = card_h(top);
    const int x = card_x(slot), y = card_y(slot, top);
    const bool sel = slot == v.selected;
    const int index = v.offset + slot;

    button(g_root, "", x, y, cw, ch, [index] { app_open_detail(index, false); }, false, false,
           nullptr);
    // 空文字的 button() 只给一块可点的底,封面/标题/作者由下面几行补进去。
    lv_obj_t *card = lv_obj_get_child(g_root, -1);
    lv_obj_set_style_border_width(card, sel ? px(2) : px(1), 0);
    lv_obj_set_style_border_color(card, lv_color_hex(sel ? C_pink : C_line), 0);

    // 封面照 16:9 摆,宽度照卡片宽。搜索页顶上多一条输入框,卡片矮一截 —— 这时按
    // 余高缩封面,别把标题挤没;封面宽仍由高推出来,拉伸不会变形。
    const int pad = px(6), text_min = px(110);
    int cover_w = cw - 2 * pad, cover_h = cover_w * 9 / 16;
    const int room = ch - 2 * pad - text_min;
    if(cover_h > room) {
        cover_h = std::max(px(54), room);
        cover_w = cover_h * 16 / 9;
    }
    const int cover_x = pad + (cw - 2 * pad - cover_w) / 2;

    box(card, cover_x, pad, cover_w, cover_h, C_dim, px(7));
    label(card, LV_SYMBOL_PLAY, cover_x, pad + cover_h / 2 - px(18), cover_w, px(35), C_pink,
          g_font_big);
    lv_obj_set_style_text_align(lv_obj_get_child(card, -1), LV_TEXT_ALIGN_CENTER, 0);
    if(!c.poster.empty()) {
        lv_obj_t *im = lv_image_create(card);
        lv_image_set_src(im, ("A:" + c.poster).c_str());
        lv_obj_set_pos(im, cover_x, pad);
        lv_obj_set_size(im, cover_w, cover_h);
        // 封面是照 16:9 向 CDN 要的(@192w_108h),和这块框同一个比例,拉伸不会变形。
        lv_image_set_inner_align(im, LV_IMAGE_ALIGN_STRETCH);
        lv_obj_remove_flag(im, LV_OBJ_FLAG_CLICKABLE);
    }
    const int ty = pad + cover_h + px(6);
    label(card, c.title, pad + px(3), ty, cw - 2 * (pad + px(3)), ch - ty - px(28), C_ink,
          g_ui_font, LV_LABEL_LONG_DOT);
    if(v.page != Page::Search)
        label(card, c.author, pad + px(3), ch - px(26), cw - 2 * (pad + px(3)), px(22), C_muted,
              g_font_small);
    else if(c.duration > 0) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%d:%02d", c.duration / 60, c.duration % 60);
        label(card, buf, pad + px(3), ch - px(26), cw - 2 * (pad + px(3)), px(22), C_muted,
              g_font_small);
    }
}

void build_list(const AppView &v) {
    int top = content_top();
    if(v.page == Page::Search) {
        g_field = lv_textarea_create(g_root);
        lv_obj_set_pos(g_field, px(14), top);
        lv_obj_set_size(g_field, screen_w() - px(28) - px(170), px(44));
        lv_textarea_set_one_line(g_field, true);
        lv_textarea_set_max_length(g_field, 160);
        lv_textarea_set_placeholder_text(g_field, "关键词 / BV 号 / 视频链接");
        lv_textarea_set_text(g_field, g_edit.c_str());
        lv_obj_set_style_bg_color(g_field, lv_color_hex(C_surface), 0);
        lv_obj_set_style_bg_opa(g_field, LV_OPA_COVER, 0);
        lv_obj_set_style_text_color(g_field, lv_color_hex(C_ink), 0);
        lv_obj_set_style_text_font(g_field, g_ui_font, 0);
        lv_obj_set_style_border_width(g_field, px(1), 0);
        lv_obj_set_style_border_color(g_field, lv_color_hex(g_search_focus ? C_pink : C_line), 0);
        lv_obj_set_style_pad_all(g_field, px(8), 0);
        lv_obj_set_style_radius(g_field, px(8), 0);
        if(g_search_focus) lv_obj_add_state(g_field, LV_STATE_FOCUSED);
        lv_obj_add_event_cb(g_field, [](lv_event_t *) {
            if(g_search_focus) return;
            g_search_focus = true;
            mark_dirty();
        }, LV_EVENT_CLICKED, nullptr);
        // 输入的串随时留一份在 g_edit 里 —— 重建(翻页/状态变化都会重建)时拿它
        // 把框里的内容填回去,不然打一半的字会被清掉。
        lv_obj_add_event_cb(g_field, [](lv_event_t *) {
            if(g_field) g_edit = lv_textarea_get_text(g_field);
        }, LV_EVENT_VALUE_CHANGED, nullptr);
        button(g_root, "搜索", screen_w() - px(14) - px(160), top, px(160), px(44), [] {
            if(g_field) app_search_submit(lv_textarea_get_text(g_field));
        }, true, false, g_ui_font);
        top += px(56);
    }

    const int shown = std::min<int>(kPerPage, (int)v.cards.size() - v.offset);
    for(int i = 0; i < shown; i++) build_card(v, i, top);

    if(v.cards.empty()) {
        const char *hint = "正在加载视频…";
        if(v.page == Page::Search) hint = "输入关键词或 BV 号开始搜索";
        else if(v.page == Page::Saved) hint = "收藏的视频会保存在这里。";
        else if(v.page == Page::History) hint = "播放过的视频会出现在这里。";
        else if(!v.busy) hint = "暂时没有视频,按 R 重试";
        label(g_root, hint, px(14), top + px(60), screen_w() - px(28), px(60), C_muted, g_ui_font);
    }

    // 翻页:放进底部状态行的右端,别再单独占一行(竖向空间本来就紧)。
    if(v.page == Page::Home || v.page == Page::Search) {
        button(g_root, "‹", screen_w() - px(92), bar_y() + px(4), px(38), px(32),
               [] { app_page_step(-1); }, false, false, g_ui_font);
        button(g_root, "›", screen_w() - px(46), bar_y() + px(4), px(38), px(32),
               [] { app_page_step(1); }, false, false, g_ui_font);
        const char *unit = v.page == Page::Search ? "页" : "批";
        char buf[64];
        std::snprintf(buf, sizeof buf, "第 %d %s · %d/%d", v.api_page, unit, v.offset / kPerPage + 1,
                      std::max(1, ((int)v.cards.size() + kPerPage - 1) / kPerPage));
        lv_obj_t *p = label(g_root, buf, screen_w() - px(310), bar_y() + px(8), px(210), px(26),
                            C_muted, g_font_small);
        lv_obj_set_style_text_align(p, LV_TEXT_ALIGN_RIGHT, 0);
    }
}

// ===========================================================================
// 详情页
// ===========================================================================

void build_detail(const AppView &v) {
    const Detail &d = v.detail;
    const int top = content_top();
    const int lx = px(14), lw = px(340);
    const int cover_h = lw * 9 / 16;

    if(!d.poster.empty()) {
        lv_obj_t *im = lv_image_create(g_root);
        lv_image_set_src(im, ("A:" + d.poster).c_str());
        lv_obj_set_pos(im, lx, top);
        lv_obj_set_size(im, lw, cover_h);
        // 封面是照 16:9 向 CDN 要的(@192w_108h),和这块框同一个比例,拉伸不会变形。
        lv_image_set_inner_align(im, LV_IMAGE_ALIGN_STRETCH);
        lv_obj_remove_flag(im, LV_OBJ_FLAG_CLICKABLE);
    } else {
        box(g_root, lx, top, lw, cover_h, C_dim, px(10));
        label(g_root, LV_SYMBOL_PLAY, lx, top + cover_h / 2 - px(18), lw, px(35), C_pink, g_font_big);
        lv_obj_set_style_text_align(lv_obj_get_child(g_root, -1), LV_TEXT_ALIGN_CENTER, 0);
    }

    // 操作按钮钉在封面下面,不再往页底堆 —— 字号一放大,原来 y=640 那排会掉出屏幕。
    const int ay = top + cover_h + px(12);
    button(g_root, "播放 P" + std::to_string(v.part + 1), lx, ay, px(200), px(48),
           [] { app_start_video(); }, true, false, g_ui_font);
    button(g_root, v.saved ? "取消收藏" : "收藏", lx + px(212), ay, px(128), px(48),
           [] { app_toggle_saved(); }, false, v.saved, g_font_small);
    button(g_root, "P 上个", lx, ay + px(56), px(162), px(44), [] { app_adjacent(-1); }, false, false,
           g_font_small);
    button(g_root, "O 下个", lx + px(174), ay + px(56), px(162), px(44), [] { app_adjacent(1); },
           false, false, g_font_small);

    const int dy = ay + px(112);
    box(g_root, lx, dy, lw, std::max(px(60), grid_bottom() - dy), C_surface, px(10));
    label(g_root, d.desc.empty() ? "这个视频没有简介。" : d.desc, lx + px(12), dy + px(12),
          lw - px(24), std::max(px(36), grid_bottom() - dy - px(24)), C_muted, g_font_small,
          LV_LABEL_LONG_WRAP);

    const int rx = lx + lw + px(16);
    const int rw = screen_w() - rx - px(14);
    label(g_root, d.title, rx, top, rw, px(56), C_ink, g_ui_font, LV_LABEL_LONG_DOT);
    label(g_root, d.author + "  ·  " + d.bvid, rx, top + px(60), rw, px(26), C_muted, g_font_small);

    // 分 P:一屏 7 项,窗口跟着选中项滚
    const int n = (int)d.parts.size();
    const int visible = 7;
    int first = 0;
    if(n > visible) first = std::clamp(v.part - visible / 2, 0, n - visible);
    const int py = top + px(100);
    for(int i = first; i < std::min(first + visible, n); i++) {
        const int y = py + (i - first) * px(46);
        char buf[256];
        std::snprintf(buf, sizeof buf, "P%d  %s", i + 1, d.parts[(size_t)i].name.c_str());
        button(g_root, buf, rx, y, rw, px(42), [i] { app_part_step(i - app_view().part); }, false,
               i == v.part, g_font_small);
    }
    if(n > visible)
        label(g_root, "共 " + std::to_string(n) + " 个分 P", rx, py + visible * px(46) + px(2), rw,
              px(24), C_muted, g_font_small);
}

// ===========================================================================
// 账号页
// ===========================================================================

void build_account(const AppView &v) {
    const int top = content_top(), lx = px(14);
    label(g_root, "扫码登录", lx, top, px(400), px(34), C_ink, g_font_big);

    if(!v.qr_url.empty()) {
        const int qr = px(220);
        lv_obj_t *q = lv_qrcode_create(g_root);
        lv_qrcode_set_size(q, qr);
        lv_qrcode_set_dark_color(q, lv_color_hex(0x111111));
        lv_qrcode_set_light_color(q, lv_color_hex(0xffffff));
        lv_obj_set_pos(q, lx, top + px(48));
        lv_obj_set_style_border_width(q, px(10), 0);
        lv_obj_set_style_border_color(q, lv_color_hex(0xffffff), 0);
        lv_qrcode_update(q, v.qr_url.data(), (uint32_t)v.qr_url.size());

        const int rx = lx + qr + px(32);
        const int ry = top + px(48);
        label(g_root, "打开手机哔哩哔哩\n扫描左侧二维码\n并在手机上确认登录", rx, ry, px(520), px(110),
              C_ink, g_ui_font);
        button(g_root, "刷新二维码", rx, ry + px(150), px(200), px(48), [] { app_make_qr(); }, false,
               false, g_ui_font);
        label(g_root, "二维码 3 分钟内有效", rx + px(220), ry + px(162), px(300), px(26), C_muted,
              g_font_small);
        return;
    }

    const std::string text =
        v.account_name == "游客"
            ? "游客可以浏览和播放公开视频。\n登录信息只保存在这台设备上。"
            : "当前账号:" + v.account_name + "\n收藏和观看记录仍保存在本机。";
    label(g_root, text, lx, top + px(66), px(600), px(100), C_muted, g_ui_font);
    if(v.account_name == "游客")
        button(g_root, "生成登录二维码", lx, top + px(196), px(240), px(50), [] { app_make_qr(); },
               true, false, g_ui_font);
    else
        button(g_root, "退出账号", lx, top + px(196), px(180), px(50), [] { app_logout(); }, false,
               false, g_ui_font);
    label(g_root, "按 R 生成 / 刷新登录二维码", lx, top + px(276), px(600), px(28), C_muted,
          g_font_small);
}

// ===========================================================================
// 播放页
// ===========================================================================

// 画面几何:上面avail_h 给画面,底下 bar_h 给控制条。填满 = 拉满整块画面区,
// 完整画面 = 按源比例居中 + 上下留黑。
void video_geometry(bool fill, int &x, int &y, int &w, int &h) {
    const int sw = screen_w(), sh = screen_h();
    const int avail_h = sh - px(150);
    const int src_w = std::max(1, app_player().source_w());
    const int src_h = std::max(1, app_player().source_h());
    if(fill) {
        w = sw;
        h = avail_h;
    } else {
        const double s = std::min(double(sw) / src_w, double(avail_h) / src_h);
        w = std::max(16, int(src_w * s));
        h = std::max(16, int(src_h * s));
    }
    x = (sw - w) / 2;
    y = (avail_h - h) / 2;
}

void build_video(const AppView &v) {
    const int sh = screen_h();
    const int bar_h = px(150);
    const int bar_y = sh - bar_h;
    int vx = 0, vy = 0, vw = 0, vh = 0;
    video_geometry(v.fill, vx, vy, vw, vh);
    app_set_viewport(vw, vh);

    // 点画面任意处 = 显隐控制条
    lv_obj_t *hit = box(g_root, 0, 0, screen_w(), bar_y, C_bg, 0);
    lv_obj_add_flag(hit, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_opa(hit, LV_OPA_TRANSP, 0);
    lv_obj_add_event_cb(hit, [](lv_event_t *) { app_toggle_controls(); }, LV_EVENT_CLICKED, nullptr);

    g_v_canvas = lv_canvas_create(g_root);
    lv_canvas_set_buffer(g_v_canvas, const_cast<uint16_t *>(app_player().pixels()), vw, vh,
                         LV_COLOR_FORMAT_RGB565);
    lv_obj_set_pos(g_v_canvas, vx, vy);
    lv_obj_remove_flag(g_v_canvas, LV_OBJ_FLAG_CLICKABLE);
    g_v_vw = vw;
    g_v_vh = vh;
    g_v_serial = app_player().serial();

    // 顶栏:标题 + 上下个
    g_v_top = box(g_root, 0, 0, screen_w(), px(56), C_bg, 0);
    lv_obj_set_style_bg_opa(g_v_top, LV_OPA_80, 0);
    label(g_v_top, v.detail.title, px(12), px(14), px(720), px(28), C_ink, g_font_small);
    button(g_v_top, "P 上个", px(760), px(6), px(110), px(44), [] { app_adjacent(-1); }, false,
           false, g_font_small);
    button(g_v_top, "O 下个", px(880), px(6), px(110), px(44), [] { app_adjacent(1); }, false,
           false, g_font_small);

    // 控制条
    g_v_bar = box(g_root, 0, bar_y, screen_w(), bar_h, C_bg, 0);
    g_v_progress = lv_slider_create(g_v_bar);
    lv_obj_set_pos(g_v_progress, px(22), px(14));
    lv_obj_set_size(g_v_progress, screen_w() - px(44), px(14));
    lv_slider_set_range(g_v_progress, 0, 1000);
    lv_obj_set_style_bg_color(g_v_progress, lv_color_hex(C_pink), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(g_v_progress, lv_color_hex(C_pink), LV_PART_KNOB);
    lv_obj_set_ext_click_area(g_v_progress, px(10));
    lv_obj_add_event_cb(g_v_progress, [](lv_event_t *e) {
        const lv_event_code_t c = lv_event_get_code(e);
        if(c == LV_EVENT_PRESSED) g_v_dragging = true;
        else if(c == LV_EVENT_PRESS_LOST) g_v_dragging = false;
        else if(c == LV_EVENT_RELEASED) {
            g_v_dragging = false;
            const int dur = app_view().duration;
            app_seek(double(dur) * lv_slider_get_value((lv_obj_t *)lv_event_get_target(e)) / 1000.0);
        }
    }, LV_EVENT_ALL, nullptr);

    g_v_time = label(g_v_bar, "", px(22), px(36), px(240), px(28), C_ink, g_font_small);
    g_v_state = label(g_v_bar, "", px(280), px(36), screen_w() - px(300), px(28), C_muted,
                      g_font_small);

    const int by = px(72), bh = px(44);
    button(g_v_bar, "−10s", px(22), by, px(84), bh, [] { app_seek_relative(-10); }, false, false,
           g_font_small);
    lv_obj_t *pb = button(g_v_bar, "暂停", px(114), by, px(96), bh, [] { app_toggle_pause(); }, false,
                          false, g_font_small);
    g_v_pause = lv_obj_get_child(pb, -1);
    button(g_v_bar, "+10s", px(218), by, px(84), bh, [] { app_seek_relative(10); }, false, false,
           g_font_small);
    button(g_v_bar, "静音", px(310), by, px(88), bh, [] { app_toggle_mute(); }, false, false,
           g_font_small);
    button(g_v_bar, "−1min", px(406), by, px(100), bh, [] { app_seek_relative(-60); }, false, false,
           g_font_small);
    button(g_v_bar, "+1min", px(514), by, px(100), bh, [] { app_seek_relative(60); }, false, false,
           g_font_small);
    lv_obj_t *fb = button(g_v_bar, "填满宽度", px(622), by, px(160), bh, [] { app_toggle_fill(); },
                          false, false, g_font_small);
    g_v_fit = lv_obj_get_child(fb, -1);
    button(g_v_bar, "停止", px(790), by, px(100), bh, [] { app_stop_video(); }, false, false,
           g_font_small);

    label(g_v_bar, "音量用实体键 ◯/⬠ + Ctrl · H 显隐控件 · F 切画面 · Esc 停止", px(22), px(120),
          screen_w() - px(44), px(26), C_muted, g_font_small);

    g_v_loading = box(g_root, 0, 0, screen_w(), px(56), C_bg, 0);
    label(g_v_loading, "正在切换 / 加载视频…", px(12), px(14), screen_w() - px(24), px(28), C_ink,
          g_font_small);

    // 初始显隐:按当前状态摆一次
    if(v.controls) {
        lv_obj_remove_flag(g_v_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(g_v_top, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(g_v_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(g_v_top, LV_OBJ_FLAG_HIDDEN);
    }
    const bool loading = !v.loaded;
    if(loading) lv_obj_remove_flag(g_v_loading, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(g_v_loading, LV_OBJ_FLAG_HIDDEN);
}

// ===========================================================================
// 渲染
// ===========================================================================

void render() {
    const AppView v = app_view();
    clear_root();
    lv_obj_set_style_bg_color(g_root, lv_color_hex(C_bg), 0);
    lv_obj_set_style_bg_opa(g_root, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(g_root, lv_color_hex(C_ink), 0);
    if(g_ui_font) lv_obj_set_style_text_font(g_root, g_ui_font, 0);

    if(v.playing) {
        build_video(v);
    } else {
        build_chrome(v);
        if(v.page == Page::Detail) build_detail(v);
        else if(v.page == Page::Account) build_account(v);
        else build_list(v);
    }
    draw_osd();
    if(g_field) ime_bar_refresh(g_field);
    else ime_bar_refresh(nullptr);

    // clear_root() 把挂在 g_root 上的语音浮层也清掉了,当场画回来(见 bil_voice_style)。
    voice_overlay::sync(bil_voice_style());

    g_epoch = app_epoch();
    g_dirty = false;
}

// 播放页每帧的增量更新:进度、时间、状态、暂停/画面按钮文字、画面数据。
void render_live() {
    const AppView v = app_view();
    if(!v.playing) {
        if(g_footer) lv_label_set_text(g_footer, v.status.c_str());
        if(g_field) ime_bar_refresh(g_field);
        else ime_bar_refresh(nullptr);
        return;
    }

    // 源尺寸变了(第一帧刚到)可能要重排画布
    int vx = 0, vy = 0, vw = 0, vh = 0;
    video_geometry(v.fill, vx, vy, vw, vh);
    if(g_v_canvas && (vw != g_v_vw || vh != g_v_vh)) {
        render();
        return;
    }

    if(g_v_progress && !g_v_dragging && v.duration > 0)
        lv_slider_set_value(g_v_progress, std::clamp(int(v.position * 1000 / v.duration), 0, 1000),
                            LV_ANIM_OFF);
    auto clock_text = [](double sec) {
        const int s = std::max(0, int(sec));
        char buf[32];
        std::snprintf(buf, sizeof buf, "%d:%02d", s / 60, s % 60);
        return std::string(buf);
    };
    if(g_v_time)
        lv_label_set_text(g_v_time, (clock_text(v.position) + " / " + clock_text(v.duration)).c_str());
    if(g_v_state) lv_label_set_text(g_v_state, v.status.c_str());
    if(g_v_pause) lv_label_set_text(g_v_pause, v.paused ? "继续" : "暂停");
    if(g_v_fit) lv_label_set_text(g_v_fit, v.fill ? "填满宽度" : "完整画面");
    if(g_v_top && !v.controls) lv_obj_add_flag(g_v_top, LV_OBJ_FLAG_HIDDEN);
    else if(g_v_top) lv_obj_remove_flag(g_v_top, LV_OBJ_FLAG_HIDDEN);
    if(g_v_bar && !v.controls) lv_obj_add_flag(g_v_bar, LV_OBJ_FLAG_HIDDEN);
    else if(g_v_bar) lv_obj_remove_flag(g_v_bar, LV_OBJ_FLAG_HIDDEN);
    if(g_v_loading) {
        if(v.loaded && !v.paused && !v.video_error.empty()) lv_obj_remove_flag(g_v_loading, LV_OBJ_FLAG_HIDDEN);
        else if(v.loaded) lv_obj_add_flag(g_v_loading, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_remove_flag(g_v_loading, LV_OBJ_FLAG_HIDDEN);
    }
    if(g_v_canvas && app_player().serial() != g_v_serial) {
        g_v_serial = app_player().serial();
        lv_obj_invalidate(g_v_canvas);
    }
    if(g_osd_until && tick_ms() > g_osd_until) {
        g_osd_kind = 0;
        render();
    }
}

// 小智语音浮层。这个界面按一下键就 clear_root()(见 render),浮层挂在 g_root 上
// 会被一并清掉 —— 所以 render 末尾得 sync 一次当场画回来,光靠 ui_tick 的 150ms
// 轮询会每按一个键就闪一下。播放页不走 clear_root,不用管。
voice_overlay::Style bil_voice_style() {
    voice_overlay::Style st;
    st.root = g_root;
    st.font = g_ui_font;
    st.bg = lv_color_hex(C_bg);
    st.fg = lv_color_hex(C_ink);
    st.muted = lv_color_hex(C_muted);
    st.screen_w = screen_w();
    st.screen_h = screen_h();
    st.bottom = screen_h();
    st.px = px;
    return st;
}

}  // namespace

// ===========================================================================
// 对外接口
// ===========================================================================

void ui_create() {
    apply_palette();
    load_fonts();
    g_root = lv_screen_active();
    lv_obj_remove_flag(g_root, LV_OBJ_FLAG_SCROLLABLE);
    g_epoch = 0;
    render();
}

void ui_reload_font() {
    apply_palette();
    load_fonts();
    render();
}

void ui_tick() {
    voice_overlay::tick(bil_voice_style());
    if(g_osd_until && tick_ms() > g_osd_until && !app_view().playing) {
        g_osd_kind = 0;
        g_osd_until = 0;
        render();
        return;
    }
    const unsigned long long epoch = app_epoch();
    const unsigned long long rev = app_revision();
    if(epoch != g_epoch) {
        render();
        return;
    }
    if(app_view().playing) {
        render_live();
        g_rev = rev;
        g_dirty = false;
        return;
    }
    if(g_dirty || rev != g_rev) render_live();
    g_rev = rev;
    g_dirty = false;

    // 语音听写:识别结果落到搜索框(只有搜索页有它)。插入要走 mark_dirty,不然
    // 下一次 tick 不会重画。这页底栏就是 g_status 那句话,借它显示错误 —— 录音/识别
    // 中的提示不往那儿写,因为一轮结束之后没有「原来的那句话」可以还回去。
    std::string verr;
    if(voice_hold_poll(g_field, verr)) mark_dirty();
    if(!verr.empty()) app_set_status(verr);
}

bool ui_should_quit() { return g_should_quit.load(); }

bool ui_key(int key) {
    if(voice_overlay::handle_key(key)) return true;
    mark_dirty();
    if(key == KEY_BACK_TO_LAUNCHER) {
        app_stop_video();   // 别让 ffmpeg 在换屏之后还在出声
        g_should_quit.store(true);
        return true;
    }
    if(key == KEY_POWER) return true;   // 电源菜单归启动器管,这里只吞掉
    if(key == KEY_BACKLIGHT_UP || key == KEY_BACKLIGHT_DOWN) {
        static const int kLevels[] = {5, 10, 20, 30, 40, 50, 60, 70, 80, 90, 100};
        constexpr int n = (int)(sizeof kLevels / sizeof kLevels[0]);
        int cur = g_settings.backlight_percent();
        if(cur <= 0) cur = backlight_current_percent();
        if(cur <= 0) cur = 100;
        int best = 0;
        for(int i = 0; i < n; i++)
            if(std::abs(kLevels[i] - cur) < std::abs(kLevels[best] - cur)) best = i;
        best = std::clamp(best + (key == KEY_BACKLIGHT_UP ? 1 : -1), 0, n - 1);
        if(g_settings.backlight_percent() != kLevels[best]) {
            g_settings.set("backlight", std::to_string(kLevels[best]));
            backlight_set_percent(kLevels[best]);
        }
        g_osd_kind = 'b';
        g_osd_until = tick_ms() + 1600;
        return true;
    }
    // 音量在共用输入层就地改掉了(linux_input.cpp),这里只亮个百分比浮层。
    if(key == KEY_VOLUME_UP || key == KEY_VOLUME_DOWN) {
        g_osd_kind = 'v';
        g_osd_until = tick_ms() + 1600;
        return true;
    }
    if(key == KEY_IME_TOGGLE) {
        typix_ime().toggle();
        mark_dirty();
        return true;
    }
    if(key == KEY_REFRESH) {
        app_reload();
        return true;
    }
    if(g_field && g_search_focus) {
        TypixIme &ime = typix_ime();
        if(key == 27) {   // Esc:先退出编辑;再按一次才回上一页
            g_search_focus = false;
            ime.set_active(false);
            mark_dirty();
            return true;
        }
        if(key == KEY_IME_TOGGLE) {
            ime.toggle();
            mark_dirty();
            return true;
        }
        // 控制台这条通路把回车送成 '\r',而 fcitx5 的键表里只有 '\n' 是 Return —— 不
        // 归一化的话组字时回车会落到「Ctrl+字母」那一支被吃掉(GTD 里踩过同一个坑)。
        int k = key == '\r' ? '\n' : key;
        std::string out;
        if(ime.handle_key(k, out)) {
            if(!out.empty()) lv_textarea_add_text(g_field, out.c_str());
            mark_dirty();
            return true;
        }
        if(k == '\n') {   // 回车:提交搜索
            g_search_focus = false;
            ime.set_active(false);
            app_search_submit(lv_textarea_get_text(g_field));
            return true;
        }
        if(k == KEY_LEFT) { lv_textarea_cursor_left(g_field); return true; }
        if(k == KEY_RIGHT) { lv_textarea_cursor_right(g_field); return true; }
        if(k == KEY_HOME) { lv_textarea_set_cursor_pos(g_field, 0); return true; }
        if(k == KEY_END) { lv_textarea_set_cursor_pos(g_field, LV_TEXTAREA_CURSOR_LAST); return true; }
        if(k == 8) { lv_textarea_delete_char(g_field); mark_dirty(); return true; }
        if(k == 127) { lv_textarea_delete_char_forward(g_field); mark_dirty(); return true; }
        if(k >= 32 && k < 127) {
            lv_textarea_add_char(g_field, (uint32_t)k);
            mark_dirty();
            return true;
        }
        return true;   // 焦点在输入框上,别的键一律吞掉
    }
    // 搜索页按到字母数字就自动进输入框,不用先点一下 —— 这台机器以键盘为主。
    if(g_field && key >= 32 && key < 127) {
        g_search_focus = true;
        lv_textarea_add_char(g_field, (uint32_t)key);
        mark_dirty();
        return true;
    }
    return app_key(key);
}

// ===========================================================================
// linux_input.cpp 要的那几个符号
// ===========================================================================

extern "C" void app_ui_handle_key(int key) { ui_key(key); }

extern "C" void app_ui_request_quit() {
    // Ctrl+Q。和 △ 同一条路:回启动器。
    app_stop_video();
    g_should_quit.store(true);
}

extern "C" bool app_ui_is_main_screen() {
    // 只有主界面(没有播放页)时 Ctrl+Q 才生效,和 weather/GTD 一致。
    return !app_view().playing;
}

// 按住空格说话。只有搜索页那个搜索框存在时才接管,别的页面长按空格什么都不做。
// 退格抹掉 tty 已经打进搜索框的那个空格、开录、松手收尾都在 voice_hold 里。
extern "C" bool app_ui_voice_hold_begin() {
    if(!g_field) return false;
    return voice_hold_begin();
}

extern "C" void app_ui_voice_hold_end() { voice_hold_end(); }
