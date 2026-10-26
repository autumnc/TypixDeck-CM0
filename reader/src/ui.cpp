#include "ui.h"

#include "achievements.h"
#include "app.h"
#include "backlight.h"
#include "file_util.h"
#include "key_codes.h"
#include "reader_page.h"
#include "settings.h"
#include "shelf.h"
#include "stats_store.h"
#include "theme.h"
#include "ui_edit.h"
#include "ui_kit.h"
#include "ui_list.h"
#include "ui_notes.h"
#include "ui_reader.h"
#include "ui_settings.h"
#include "ui_shelf.h"
#include "ui_stats.h"
#include "ui_weread.h"
#include "weread/weread_service.h"
#include "font_manager.h"
#include "util.h"
#include "voice_overlay.h"

#include <cstdio>
#include <cstring>
#include <ctime>
#include <unistd.h>
#include <string>

#include <lvgl.h>

// ===========================================================================
// 顶层布局
// ===========================================================================
//
// g_root 是长生命周期的那一个(它承载阅读页的 canvas,不能重建),g_layer 是每帧
// 现删现建的内容层:所有界面 chrome 都挂在它下面,重画就是把整层丢掉重来。
// 点击靠不是控件回调,而是 ui_kit 里那张命中表 —— 控件随时会被删掉,回调却还挂
// 在上面,反查起来容易悬空。
//
// 阅读页的整页 canvas 也挂在 g_root 上(layer 之下的第 0 号子对象),换屏时只
// 把它隐藏起来,不销毁 —— 重建一次要重画上万个字形。

static lv_obj_t *g_root = nullptr;
// 内容层:每帧重建。canvas 之上、提示条之下。
static lv_obj_t *g_layer = nullptr;
static lv_font_t *g_ui_font = nullptr;
static int g_ui_font_size = 34;

namespace {

// 底部提示条。到点自己消失,不用调用方去清 —— 但那个「到点」是由 ui_tick 里的
// notice_expire() 主动重画一次兑现的,不是光靠 draw_notice() 那边不画。
std::string g_notice_text;
uint32_t g_notice_until = 0;

enum class Screen { Library, WeRead, Stats, Notes, Settings, Reader };
Screen g_screen = Screen::Library;

// 背光条
lv_obj_t *g_bl_osd = nullptr;
lv_obj_t *g_bl_osd_fill = nullptr;
lv_obj_t *g_bl_osd_pct = nullptr;
uint32_t g_bl_osd_until = 0;

// 阅读进度落盘。每翻一页都写一次太频(写的是整个最近列表),所以隔几秒才落一次;
// 退出前和换书时强制落 —— 那两处丢了就真丢了。
uint32_t g_progress_saved_at = 0;
constexpr uint32_t kProgressIntervalMs = 3000;

}  // namespace

// ===========================================================================
// 尺寸 / 字体
// ===========================================================================

// 基准字号 27:界面上写死的像素值是照这个字号量出来的,字号一改,纵向尺寸一律
// 过这里按同比例换算。横向不缩放 —— 屏宽是定死的,宽度跟着字号变只会把排版拉乱。
static constexpr int k_ui_ref_font = 27;

int ui_px(int base) { return (base * g_ui_font_size + k_ui_ref_font / 2) / k_ui_ref_font; }

int ui_line_h() { return g_ui_font ? lv_font_get_line_height(g_ui_font) : 0; }

static int screen_w() { return lv_display_get_horizontal_resolution(nullptr); }
static int screen_h() { return lv_display_get_vertical_resolution(nullptr); }

// 主页类屏顶上那条标题栏的高度。内容区从它下面开始。
static int home_bar_h() { return ui_line_h() + ui_px(10); }
// 底下那条 tab 栏的高度。
static int home_tab_h() { return ui_line_h() + ui_px(20); }

int ui_home_top() { return home_bar_h() + ui_px(16); }
int ui_home_bottom() { return screen_h() - home_tab_h(); }

// 小智语音浮层。挂在 g_root 上而不是每帧重建的 g_layer —— 后者每帧被删,浮层
// 会跟着一起没。代价是画完内容层要把它抬回最上面(见 ui_render 末尾)。
static voice_overlay::Style reader_voice_style() {
    voice_overlay::Style st;
    st.root = g_root;
    st.font = g_ui_font;
    st.bg = g_theme.bg;
    st.fg = g_theme.fg;
    st.muted = g_theme.muted;
    st.screen_w = screen_w();
    st.screen_h = screen_h();
    st.bottom = ui_home_bottom();
    st.px = ui_px;
    st.blocked = [] { return ui_edit::active() || ui_settings::overlay_open(); };
    return st;
}

void ui_notice(const std::string &text) {
    app_post([text] {
        g_notice_text = text;
        g_notice_until = app_now_ms() + 3000;
        app_invalidate();
    });
}

namespace {

void progress_flush(bool force) {
    if(!reader_page::is_open()) return;
    const uint32_t now = app_now_ms();
    if(!force && now - g_progress_saved_at < kProgressIntervalMs) return;
    g_progress_saved_at = now;
    shelf::touch(reader_page::path(), reader_page::title(), reader_page::chapter_index(),
                 reader_page::char_offset());
    // 最近列表变了,书架那一屏的内容跟着变。
    ui_shelf::reload();
}

// 阅读时的每个动作都算「在读」。时长记在两处:这里管有人操作的时刻,ui_tick 里的
// stats::tick() 管长时间不翻页的空档(60 秒一次心跳)。
void stats_note_reading() {
    if(!reader_page::is_open()) return;
    stats::note_activity();
    const int pct = reader_page::percent();
    stats::update_progress(pct, pct >= 100);
}

// 一次阅读会话收尾。先让 stats 结账(不满 3 分钟的那次不计入),再把结果喂给成就。
void stats_end_reading() {
    if(!stats::in_session()) return;
    stats::end_session();
    achievements::record_session(stats::last_session());
}

static lv_color_t col(uint32_t hex) { return lv_color_hex(hex); }

}  // namespace

// ===========================================================================
// 背光条
// ===========================================================================

static void backlight_osd_hide() {
    if(g_bl_osd) {
        lv_obj_delete(g_bl_osd);
        g_bl_osd = nullptr;
        g_bl_osd_fill = nullptr;
        g_bl_osd_pct = nullptr;
    }
}

static void backlight_osd_show() {
    backlight_osd_hide();
    const int w = ui_px(280);
    const int h = ui_px(56);
    const int x = (screen_w() - w) / 2;
    const int y = screen_h() - h - ui_px(80);
    g_bl_osd = ui_kit::box(g_layer, x, y, w, h, col(0x000000));
    lv_obj_set_style_border_width(g_bl_osd, 2, 0);
    lv_obj_set_style_border_color(g_bl_osd, g_theme.fg, 0);
    lv_obj_set_style_radius(g_bl_osd, ui_px(8), 0);

    const int pad = ui_px(16);
    const int bar_y = y + h - ui_px(16);
    const int bar_w = w - pad * 2;
    const int pct = backlight_current_percent();
    ui_kit::box(g_layer, x + pad, bar_y, bar_w, ui_px(6), g_theme.muted);
    g_bl_osd_fill = ui_kit::box(g_layer, x + pad, bar_y, bar_w * pct / 100, ui_px(6),
                                g_theme.accent);

    char buf[32];
    snprintf(buf, sizeof(buf), "背光 %d%%", pct);
    lv_obj_t *label = ui_kit::label(g_layer, buf, col(0xffffff));
    lv_obj_set_pos(label, x + pad, y + ui_px(8));
    g_bl_osd_pct = label;
    g_bl_osd_until = app_now_ms() + 1500;
}

// steps 是 raw 档位数(一般是 ±1),不是百分比 —— 见下面注释。
static void backlight_step(int steps) {
    // 按硬件的最小步长走,不按百分比。这台机器 max_brightness=15,±5% 折成 raw
    // 只有 0.75 个单位,乘回去夹成整数就永远停在原地 —— 15 档一个都推不动。
    const int raw = backlight_raw();
    if(raw < 0) return;
    int next = raw + (steps > 0 ? 1 : -1);
    // 0 是熄屏,不该由背光键来做 —— 那一下会让人以为机器死了。
    if(next < 1) next = 1;
    if(backlight_set_raw(next))
        g_settings.set_shared("backlight", std::to_string(backlight_current_percent()));
    backlight_osd_show();
    app_invalidate();
}

// ===========================================================================
// 空闲熄屏
// ===========================================================================
//
// 设置里那项「保持屏幕常亮」默认开着 —— 那是不管的意思。关掉之后,停止操作满
// kIdleBlankMs 就把背光按到 0。超时给得很宽:阅读页上一页文字看几分钟不动是常态,
// 那不是「没人用」,不该熄。
//
// 唤醒那一下只用来亮屏,不往下传。黑着屏的时候按下去的是哪个键、按了几下都不知道
// (键盘这头照收),让它顺手翻一页或者退出更吓人;松开再按一次才是真的操作。
// 拖动是例外 —— 拖是连续量,吞掉第一格没有意义,亮屏的同时就让它滚。

namespace {

// 停手多久熄屏。五感上「人还在」的尺度大概是几分钟,取五分钟。
constexpr uint32_t kIdleBlankMs = 5 * 60 * 1000;

uint32_t g_last_input = 0;
bool g_idle_blanked = false;
int g_idle_restore_raw = 0;

// 每次输入都过这里。返回 true 表示这次输入只用于唤醒,调用方应当丢掉它。
bool note_input() {
    g_last_input = app_now_ms();
    if(!g_idle_blanked) return false;
    g_idle_blanked = false;
    backlight_set_raw(g_idle_restore_raw);
    app_invalidate();
    return true;
}

void maybe_idle_blank() {
    if(g_idle_blanked || g_settings.keep_screen_on()) return;
    if((int32_t)(app_now_ms() - g_last_input) < (int32_t)kIdleBlankMs) return;
    const int raw = backlight_raw();
    // raw < 0 是这台机器没有背光节点 —— 熄不了,也别把「已熄」记成真。
    if(raw <= 0) return;
    if(!backlight_set_raw(0)) return;
    g_idle_restore_raw = raw;
    g_idle_blanked = true;
}

}  // namespace

// ===========================================================================
// 提示条
// ===========================================================================

static void draw_notice() {
    if(g_notice_text.empty() || (int32_t)(g_notice_until - app_now_ms()) <= 0) return;
    const int h = ui_line_h() + ui_px(16);
    const int y = screen_h() - h;
    ui_kit::box(g_layer, 0, y, screen_w(), h, g_theme.fg);
    // 字要落在带子里。挂在整屏 layer 上居中,居到的是屏幕正中 —— 黑字压在正文
    // 上(深色主题里几乎看不见),底下这条带子倒是空的。
    lv_obj_t *label = ui_kit::label(g_layer, g_notice_text, g_theme.bg);
    lv_obj_align(label, LV_ALIGN_TOP_MID, 0, y + ui_px(8));
}

// 提示条到点要重画一遍才算真的下去。只看 g_notice_until 让 draw_notice() 提前
// 返回是不够的 —— 不触发重绘,那行字就留在 framebuffer 上,一直到下一次按键或
// 触摸引起重绘才被擦掉。
static void notice_expire() {
    if(g_notice_text.empty()) return;
    if((int32_t)(g_notice_until - app_now_ms()) > 0) return;
    g_notice_text.clear();
    app_invalidate();
}

// ===========================================================================
// 主页:tab 栏 + 内容区
// ===========================================================================

// 顺序就是屏的下标(见 Screen),笔记排在统计和设置之间 —— 内容类的几个挨在一起,
// 「设置」留在最右边。数字键 1..5 直选。
static const char *const kTabs[] = {"书架", "微信读书", "统计", "笔记", "设置"};
static constexpr int kTabCount = 5;

// 切到某个主页屏。内容可能是上一次进来之后变过的,跟进来就重算。
static void enter_screen(int i) {
    g_screen = (Screen)i;
    if(g_screen == Screen::Library) {
        ui_shelf::reload();
    } else if(g_screen == Screen::WeRead) {
        ui_weread::enter();
    } else if(g_screen == Screen::Stats) {
        // 统计页看着的是「现在」的数 —— 读完一本书回来、刚调过时长,进来看的都是
        // 最新的。成就也顺手对一次账。
        achievements::reconcile();
        ui_stats::reload();
    } else if(g_screen == Screen::Notes) {
        // 可能刚在书里划了新的一条,进来要立刻看得到。
        ui_notes::enter();
    }
}

static void draw_status_bar() {
    const int h = home_bar_h();
    ui_kit::box(g_layer, 0, 0, screen_w(), h, g_theme.bg);
    ui_kit::box(g_layer, 0, h, screen_w(), 1, g_theme.muted);

    lv_obj_t *title = ui_kit::label(g_layer, "阅读", g_theme.heading);
    lv_obj_set_pos(title, ui_px(16), ui_px(5));

    char clock[32] = "";
    time_t now = time(nullptr);
    struct tm tm {};
    if(localtime_r(&now, &tm)) snprintf(clock, sizeof(clock), "%02d:%02d", tm.tm_hour, tm.tm_min);
    lv_obj_t *right = ui_kit::label(g_layer, clock, g_theme.muted);
    lv_obj_align(right, LV_ALIGN_TOP_RIGHT, -ui_px(16), ui_px(5));
}

static void draw_tabs() {
    const int w = screen_w();
    const int tab_w = w / kTabCount;
    const int h = home_tab_h();
    const int y = screen_h() - h;
    for(int i = 0; i < kTabCount; ++i) {
        const int x = tab_w * i;
        const bool sel = (int)g_screen == i;
        if(sel) ui_kit::box(g_layer, x, y, tab_w, h, g_theme.fg);
        // 选中格反白:底色是 fg,字色就得跟 bg 走,浅色主题下才不是黑底黑字。
        lv_obj_t *label = ui_kit::label(g_layer, kTabs[i], sel ? g_theme.bg : g_theme.fg);
        lv_obj_set_pos(label, x, y + ui_px(10));
        lv_obj_set_width(label, tab_w);
        // 五格摊开之后每格只有屏宽的五分之一,界面字号调大时「微信读书」四个字会顶
        // 出去。默认的换行模式会挤到第二行、压到屏外,截断成一行总比那个好看。
        // (高度不钉住的话 LONG_DOT 截不动 —— 见 ui_notes.cpp 里那段说明。)
        lv_obj_set_height(label, ui_line_h());
        lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
        ui_kit::hit(x, y, x + tab_w, y + h, [i] {
            enter_screen(i);
            app_invalidate();
        });
    }
}

static void draw_home() {
    draw_status_bar();
    switch(g_screen) {
    case Screen::Library:
        ui_shelf::draw(g_layer);
        break;
    case Screen::WeRead:
        ui_weread::draw(g_layer);
        break;
    case Screen::Stats:
        ui_stats::draw(g_layer);
        break;
    case Screen::Notes:
        ui_notes::draw(g_layer);
        break;
    case Screen::Settings:
        ui_settings::draw(g_layer);
        break;
    default:
        break;
    }
    draw_tabs();
}

// ===========================================================================
// 渲染入口
// ===========================================================================

void ui_render() {
    if(!g_root) return;

    // 内容层整层重来。阅读页的 canvas 挂在 g_root 上(不是这一层的孩子),所以
    // 活得过这一下 —— 它重建一次要重画上万个字形。背光条是挂在 layer 上的,跟着
    // 一起没,句柄得在这里统一置空。
    if(g_layer) lv_obj_delete(g_layer);
    g_bl_osd = nullptr;
    g_bl_osd_fill = nullptr;
    g_bl_osd_pct = nullptr;

    g_layer = lv_obj_create(g_root);
    lv_obj_remove_style_all(g_layer);
    lv_obj_set_pos(g_layer, 0, 0);
    lv_obj_set_size(g_layer, screen_w(), screen_h());
    lv_obj_clear_flag(g_layer, LV_OBJ_FLAG_SCROLLABLE);
    ui_kit::begin(g_layer, g_ui_font);

    reader_page::set_visible(g_screen == Screen::Reader);

    // 浮层是后画的,但命中表按顺序取,所以浮层必须排在最后 —— dispatch 从后往前扫。
    switch(g_screen) {
    case Screen::Library:
    case Screen::WeRead:
    case Screen::Stats:
    case Screen::Notes:
    case Screen::Settings: draw_home(); break;
    case Screen::Reader:
        reader_page::render(g_root);
        ui_reader::draw(g_layer);
        if(ui_settings::overlay_open()) ui_settings::draw_overlay(g_layer);
        break;
    }

    if((int32_t)(g_bl_osd_until - app_now_ms()) > 0) backlight_osd_show();

    // 内联编辑器压在所有界面之上,但压在提示条之下 —— 提示条是「给回执」的,
    // 不该被编辑器盖住。
    ui_edit::draw(g_layer);

    // 内容层是刚建的,会盖在挂在 g_root 上的语音浮层之上 —— 画完抬回来。抬在提示条
    // 之前:提示条是「回执」,照旧压在所有东西上面。
    voice_overlay::raise();

    draw_notice();
}

// ===========================================================================
// 输入
// ===========================================================================

void ui_handle_key(int key) {
    if(voice_overlay::handle_key(key)) return;
    if(note_input()) return;
    // 顶排 ✕(114)长按的 KEY_POWER:电源菜单只在启动器里有,这里直接吞掉。
    if(key == KEY_POWER) return;
    if(g_bl_osd) backlight_osd_hide();

    switch(key) {
    case KEY_QUIT:
        app_request_quit();
        return;
    case KEY_BRI_UP:
        backlight_step(+1);
        return;
    case KEY_BRI_DOWN:
        backlight_step(-1);
        return;
    default: break;
    }

    // 内联编辑器是模态的:开着的时候键都归它,连没认出来的也吃掉 —— 漏下去就会顺手
    // 把正文翻一页、把书架选中项挪走。△/背光那几个键在上面,照旧能用。
    if(ui_edit::active()) {
        ui_edit::key(key);
        app_invalidate();
        return;
    }

    // 阅读页:浮层先吃(菜单/目录/设置),没吃掉才轮到翻页。
    if(g_screen == Screen::Reader) {
        if(ui_reader::key(key)) {
            stats_note_reading();
            progress_flush(false);
            app_invalidate();
            return;
        }
        switch(key) {
        case 27:
        case 'q':
        case 'Q':
            if(ui_reader::busy()) return;  // 浮层自己处理,不该退到书架
            stats_end_reading();
            enter_screen((int)Screen::Library);
            break;
        default:
            return;
        }
        app_invalidate();
        return;
    }

    // 数字键直选 tab。
    if(key >= '1' && key < '1' + kTabCount) {
        enter_screen(key - '1');
        app_invalidate();
        return;
    }

    if(g_screen == Screen::Library && ui_shelf::key(key)) {
        app_invalidate();
        return;
    }
    if(g_screen == Screen::WeRead && ui_weread::key(key)) {
        app_invalidate();
        return;
    }
    if(g_screen == Screen::Settings && ui_settings::key(key)) {
        app_invalidate();
        return;
    }
    if(g_screen == Screen::Stats && ui_stats::key(key)) {
        app_invalidate();
        return;
    }
    if(g_screen == Screen::Notes && ui_notes::key(key)) {
        app_invalidate();
        return;
    }

    if(key == KEY_LEFT) {
        enter_screen(((int)g_screen + kTabCount - 1) % kTabCount);
        app_invalidate();
    } else if(key == KEY_RIGHT) {
        enter_screen(((int)g_screen + 1) % kTabCount);
        app_invalidate();
    }
}

void ui_handle_tap(int x, int y) {
    if(note_input()) return;
    if(!ui_kit::dispatch(x, y)) return;
    if(g_screen == Screen::Reader) stats_note_reading();
    progress_flush(false);
    app_invalidate();
}

void ui_handle_drag(int dy) {
    // 拖动是连续量,黑屏时这一格就让它滚(吞掉没意义),亮屏照旧。
    note_input();
    // 背光条是瞬时的 —— 它亮着的时候拖的是浮层背后,谁都不该动。
    if(g_bl_osd) backlight_osd_hide();
    // 现在统计、微信读书和笔记那几屏会一屏放不下。书架/设置/阅读浮层的内容都是
    // 逐行选中的列表,自己会跟着光标滚,不需要这一路。
    if(g_screen == Screen::Stats) {
        ui_stats::drag(dy);
    } else if(g_screen == Screen::WeRead) {
        ui_weread::drag(dy);
    } else if(g_screen == Screen::Notes) {
        ui_notes::drag(dy);
    } else if(g_screen == Screen::Reader) {
        // 阅读页只有注文卡片开着时才吃拖动(滚长注文),别的都不动。
        if(!ui_reader::drag(dy)) return;
    } else {
        return;
    }
    app_invalidate();
}

bool ui_handle_long_press(int x, int y) {
    if(note_input()) return false;
    if(g_bl_osd) return false;
    // 编辑器开着的时候长按是「按住不放想选字」,底下正文那一层不该再起一个选区。
    if(ui_edit::active()) return false;
    // 全工程只有阅读页吃长按 —— 别的屏收下也没有第二件事可做(长按本来就不是
    // 给列表用的),不如老实说没收,那一下还按点按算。
    if(g_screen != Screen::Reader) return false;
    const bool taken = ui_reader::long_press(x, y);
    if(taken) app_invalidate();
    return taken;
}

void ui_handle_select_move(int x, int y) {
    if(g_screen != Screen::Reader) return;
    ui_reader::select_move(x, y);
    app_invalidate();
}

void ui_handle_select_end() {
    if(g_screen != Screen::Reader) return;
    ui_reader::select_end();
    app_invalidate();
}

// ===========================================================================
// 打开 / 回到一本书
// ===========================================================================

bool ui_open_reader(const std::string &path, int chapter, int char_offset) {
    // 同一本书再点一次只是回到阅读页,位置保持不动 —— 文件列表里的书和「最近在读」
    // 里的书是同一个文件,不该因为点的地方不同就跳走。
    if(reader_page::is_open() && reader_page::path() == path) {
        g_screen = Screen::Reader;
        app_invalidate();
        return true;
    }
    // 换书了:上一本先结账,不然这段时长会记到新书名下。
    stats_end_reading();
    if(!reader_page::open(path, chapter, char_offset)) {
        const std::string &err = reader_page::error();
        ui_notice(err.empty() ? std::string("打不开这本书") : err);
        return false;
    }
    g_screen = Screen::Reader;
    progress_flush(true);
    stats::begin_session(path, reader_page::title(), reader_page::author(), reader_page::percent());
    ui_notice("← → / 空格 翻页 · Enter 菜单");
    app_invalidate();
    return true;
}

bool ui_open_reader_at(const std::string &path, int chapter, int char_offset) {
    // 书已经开着:真的挪过去。这条和上面那个只差这一个分岔 —— 从笔记跳过来点的是
    // 某一条划线,停在原地等于没反应。
    if(reader_page::is_open() && reader_page::path() == path) {
        stats_note_reading();
        g_screen = Screen::Reader;
        if(!reader_page::goto_char(chapter, char_offset)) ui_notice("这个位置跳不过去");
        app_invalidate();
        return true;
    }
    return ui_open_reader(path, chapter, char_offset);
}

void ui_close_book(const std::string &path) {
    if(!reader_page::is_open() || reader_page::path() != path) return;
    // 先结账再关:顺序反了的话这一场时长会记到下一本书头上(ui_open_reader 换书
    // 时也是这么排的)。
    stats_end_reading();
    reader_page::close();
}

// ===========================================================================
// 生命周期
// ===========================================================================

void ui_reload() {
    g_ui_font_size = g_settings.ui_font_size();
    // 界面字体跟启动器共用同一个设置键,换了这边那边一起变。设置里指的那支不在
    // 了(换了台机器、字体被删)就退回自己扫出来的那支,不然界面整片空着。
    std::string path = g_settings.ui_font_file();
    if(path.empty() || !file_exists(path)) path = g_fonts.default_font_path();
    g_ui_font = g_fonts.load(path, g_ui_font_size);
    if(!g_ui_font) {
        // 一支字体都没扫到时退回 LVGL 内置那支,界面至少还能看(中文是豆腐)。
        g_ui_font = (lv_font_t *)lv_font_default();
        g_ui_font_size = 27;
    }
}

void ui_init() {
    g_fonts.scan_defaults();
    theme_reload();
    ui_reload();

    g_root = lv_obj_create(nullptr);
    lv_obj_remove_style_all(g_root);
    lv_obj_set_style_bg_color(g_root, g_theme.bg, 0);
    lv_obj_set_style_bg_opa(g_root, LV_OPA_COVER, 0);
    lv_obj_clear_flag(g_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_screen_load(g_root);

    g_screen = Screen::Library;
    g_last_input = app_now_ms();
    ui_shelf::reset_to_root();
    // 上次退得急(断电、kill)时成就可能没来得及结账,开机对一次。
    achievements::reconcile();
    // 微信读书的 worker。它只在自己那边读写存储和网络,界面这一侧读的是快照。
    weread_service::start();
    // 输入法后端起一次就够:连不上(没有 session bus、fcitx5 没跑)会自己降级,
    // 后面靠它自己那个 lv_timer 重试,不用我们管。
    ui_edit::init();
}

// 主循环每圈调一次。记阅读时长、把攒下的成就提示弹出去。
void ui_tick() {
    voice_overlay::tick(reader_voice_style());
    stats::tick();
    // 这两个都别挪到下面那个 return 之后 —— 没成就可弹的时候它会提前走。
    maybe_idle_blank();
    notice_expire();

    // 微信读书「以云端为准」算出来的落点。拿到就翻过去 —— 这本书已经下到本机了,
    // 服务端换算出来的就是本地 EPUB 的章节下标。
    if(g_screen == Screen::WeRead) {
        const std::string &path = weread_service::book_path();
        if(!path.empty()) {
            const int jump = weread_service::take_pending_jump();
            if(jump >= 0) ui_open_reader(path, jump);
        }
    }

    if(!achievements::has_pending()) return;
    // 提示条只有一个位置,上一条还在屏幕上就等它下去再弹下一条。
    if(!g_notice_text.empty() && (int32_t)(g_notice_until - app_now_ms()) > 0) return;
    const std::string msg = achievements::pop_message();
    if(msg.empty()) return;
    // 关掉提示不等于不解锁 —— 只是不打扰,消息照丢。
    if(g_settings.achievement_popup()) ui_notice(msg);
}

void ui_shutdown() {
    // 退出前把阅读进度按实落下去,并把这一场阅读结账。
    progress_flush(true);
    stats_end_reading();
    weread_service::stop();
}

extern "C" void app_handle_key(int key) { app_post_key(key); }
