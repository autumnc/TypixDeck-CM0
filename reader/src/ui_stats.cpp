#include "ui_stats.h"

#include "achievements.h"
#include "app.h"
#include "file_util.h"
#include "key_codes.h"
#include "shelf.h"
#include "stats_store.h"
#include "theme.h"
#include "ui.h"
#include "ui_kit.h"
#include "ui_list.h"
#include "util.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace ui_stats {

namespace {

enum class Pane { Overview, Heatmap, Profile, Achievements, BookDetail };

const char *const kPanes[] = {"概览", "热力图", "画像", "成就"};
constexpr int kPaneCount = 4;

Pane g_pane = Pane::Overview;
ui_list::Model g_book_model;
ui_list::Model g_day_model;
// 单本书调整那一页看着的是哪本书(路径)。
std::string g_detail_path;
// 概览里按最近读排好的书。存指针 —— stats::books() 返回的容器在本次绘制期间
// 不会变。
std::vector<const stats::BookStat *> g_book_order;
int g_ach_scroll = 0;  // 成就那一页滚到第几行(每行两个)

// 热力图和画像是整页内容顺着往下排的,一屏放不下就靠这个像素偏移滚。另外三页
// 的内容本身就是列表,滚各自 Model 的 scroll / g_ach_scroll,不走这里。
int g_scroll = 0;
// 拖动是按像素报的,列表却只能整行滚 —— 余数攒着,不然慢拖会完全不动。
int g_drag_px = 0;

// 一档调 5 分钟。太小了按几十下也看不出变化,太大了不好微调。
constexpr int64_t kAdjustStepMs = 5 * 60 * 1000;

int screen_w() { return lv_display_get_horizontal_resolution(nullptr); }
int screen_h() { return lv_display_get_vertical_resolution(nullptr); }

int strip_h() { return ui_line_h() + ui_px(14); }
int content_top() { return ui_home_top() + strip_h(); }
int content_bottom() { return ui_home_bottom(); }

// 概览页里 8 张卡片下面那块按书统计的列表起始位置。key() 里要按同一个位置算
// 可见行数,所以只能有一处。
constexpr int kOverviewTileH = 94;
int overview_list_top() { return content_top() + (ui_px(kOverviewTileH) + ui_px(12)) * 2 + ui_px(8); }

// 内容区(页签条以下、底栏以上)的高度。能滚多远由它和内容高度一起定。
int body_h() { return content_bottom() - content_top(); }

// 拖动是按像素报的,列表只能整行滚:攒着余数,把这次能凑出的整行数交出去。
// 往零截断,所以反着拖同样留余数。
int take_rows(int dy, int row_h) {
    if(row_h <= 0) return 0;
    g_drag_px += dy;
    const int rows = g_drag_px / row_h;
    g_drag_px -= rows * row_h;
    return rows;
}

// 把整页偏移夹进 [0, 内容高 - 可见高]。定义在画像那一段(它要用三页各自的内容高)。
void clamp_scroll();

std::string day_label(uint32_t ordinal, bool with_year) {
    int year = 0;
    unsigned month = 0, day = 0;
    stats::date_from_ordinal(ordinal, year, month, day);
    char buf[24];
    if(with_year) snprintf(buf, sizeof(buf), "%04d-%02u-%02u", year, month, day);
    else snprintf(buf, sizeof(buf), "%02u-%02u", month, day);
    return buf;
}

const char *weekday_name(int wd) {
    static const char *const names[] = {"一", "二", "三", "四", "五", "六", "日"};
    return names[wd < 0 || wd > 6 ? 0 : wd];
}

std::string pct_label(uint64_t part, uint64_t whole) {
    if(whole == 0) return "—";
    return std::to_string((int)((part * 100 + whole / 2) / whole)) + "%";
}

std::string count_label(uint64_t n, const char *unit) {
    return std::to_string(n) + " " + unit;
}

// ---------------------------------------------------------------- 画件

// 一块统计卡片:左上角一行小字,左下角一个值。
void tile(lv_obj_t *layer, int x, int y, int w, int h, const std::string &label,
          const std::string &value, lv_color_t value_color) {
    lv_obj_t *box = ui_kit::box(layer, x, y, w, h, g_theme.bg);
    lv_obj_set_style_border_width(box, 1, 0);
    lv_obj_set_style_border_color(box, g_theme.muted, 0);
    lv_obj_set_style_radius(box, ui_px(6), 0);

    lv_obj_t *l = ui_kit::label(layer, label, g_theme.muted);
    lv_obj_set_pos(l, x + ui_px(14), y + ui_px(8));
    lv_obj_set_width(l, w - ui_px(24));
    lv_obj_set_height(l, ui_line_h());  // 高度不钉住,LONG_DOT 会折行而不截断(见 ui_notes.cpp 同款注释)
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);

    lv_obj_t *v = ui_kit::label(layer, value, value_color);
    lv_obj_set_pos(v, x + ui_px(14), y + h - ui_line_h() - ui_px(8));
    lv_obj_set_width(v, w - ui_px(24));
    lv_obj_set_height(v, ui_line_h());
    lv_label_set_long_mode(v, LV_LABEL_LONG_DOT);
}

// 一条横杠。permille 是千分比,画的时候才不丢小数。
void bar_h(lv_obj_t *layer, int x, int y, int w, int h, int permille, lv_color_t color) {
    if(permille < 0) permille = 0;
    if(permille > 1000) permille = 1000;
    ui_kit::box(layer, x, y, w, h, g_theme.muted);
    const int fill = w * permille / 1000;
    if(fill > 0) ui_kit::box(layer, x, y, fill, h, color);
}

void section_title(lv_obj_t *layer, int x, int y, const std::string &text) {
    lv_obj_t *l = ui_kit::label(layer, text, g_theme.heading);
    lv_obj_set_pos(l, x, y);
}

// 可以比一屏长的正文画在这个容器里:它只占页签条和底栏之间那块,往下超出的部分
// LVGL 会自己裁掉,内容就只管顺着往下排,不用再挤。
lv_obj_t *scroll_body(lv_obj_t *layer) {
    lv_obj_t *body = lv_obj_create(layer);
    lv_obj_remove_style_all(body);
    lv_obj_set_pos(body, 0, content_top());
    lv_obj_set_size(body, screen_w(), body_h());
    lv_obj_clear_flag(body, LV_OBJ_FLAG_SCROLLABLE);
    return body;
}

// ---------------------------------------------------------------- 页签条

void draw_strip(lv_obj_t *layer) {
    const int top = ui_home_top();
    const int h = strip_h();
    const int w = screen_w() / kPaneCount;
    for(int i = 0; i < kPaneCount; ++i) {
        const int x = w * i;
        // 单本书那一页是从「概览」点进去的,页签上仍然算在概览里。
        const bool sel = (int)g_pane == i || (g_pane == Pane::BookDetail && i == 0);
        if(sel) ui_kit::box(layer, x, top, w, h, g_theme.fg);
        lv_obj_t *l = ui_kit::label(layer, kPanes[i], sel ? g_theme.bg : g_theme.muted);
        lv_obj_set_pos(l, x, top + ui_px(4));
        lv_obj_set_width(l, w);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        const int pane = i;
        ui_kit::hit(x, top, x + w, top + h, [pane] {
            g_pane = (Pane)pane;
            g_ach_scroll = 0;
            g_scroll = 0;
            g_drag_px = 0;
            app_invalidate();
        });
    }
}

// ---------------------------------------------------------------- 概览

// 概览整页(8 张卡片 + 按书列表)在界面字号大时一屏放不下,和热力图/画像一样整页
// 往下滚。列表也画在同一个平移过的容器里,所以它的命中框要跟着挪(set_hit_offset_y)。

// 列表在容器里的起点(不含平移量)。
int overview_list_off() { return overview_list_top() - content_top(); }

// ui_list 那块面板自带的标题行。
int overview_list_header() { return ui_line_h() + ui_px(20); }

int overview_content_h() {
    if(g_book_order.empty()) return overview_list_off() + ui_line_h() + ui_px(24);
    return overview_list_off() + overview_list_header() +
           (int)g_book_order.size() * ui_list::row_height() + ui_px(12);
}

// 键盘把光标挪到看不见的地方时,整页跟着滚过去。列表自己那套「可见行数」在这儿
// 用不上 —— 露多少行是整页滚动说了算,不是列表自己滚出来的。
void scroll_to_row(int index) {
    if(index < 0) return;
    const int row_h = ui_list::row_height();
    const int y0 = overview_list_off() + overview_list_header() + index * row_h;
    if(y0 - g_scroll < 0) g_scroll = y0;
    else if(y0 + row_h - g_scroll > body_h()) g_scroll = y0 + row_h - body_h();
    clamp_scroll();
}

void build_book_model() {
    g_book_order.clear();
    for(const stats::BookStat &b : stats::books()) g_book_order.push_back(&b);
    // 最近读的排前面。同一时刻读的两本(几乎不可能)按路径定序,免得每次重画
    // 顺序都在跳。
    std::stable_sort(g_book_order.begin(), g_book_order.end(),
                     [](const stats::BookStat *a, const stats::BookStat *b) {
                         if(a->last_read_at != b->last_read_at)
                             return a->last_read_at > b->last_read_at;
                         return a->path < b->path;
                     });

    g_book_model.rows.clear();
    g_book_model.title = "按书统计 · " + std::to_string(g_book_order.size()) + " 本";
    for(const stats::BookStat *b : g_book_order) {
        ui_list::Row row;
        row.label = b->title.empty() ? path_basename(b->path) : b->title;
        row.value = format_reading_span((long long)b->total_ms);
        if(b->completed) row.value += " · 读完";
        else if(b->last_pct > 0) row.value += " · " + std::to_string((int)b->last_pct) + "%";
        g_book_model.rows.push_back(std::move(row));
    }
    g_book_model.clamp(64);
}

void open_book_detail(int index) {
    if(index < 0 || index >= (int)g_book_order.size()) return;
    g_detail_path = g_book_order[index]->path;
    g_day_model.sel = 0;
    g_day_model.scroll = 0;
    g_pane = Pane::BookDetail;
    g_scroll = 0;
    g_drag_px = 0;
    reload();
    app_invalidate();
}

void draw_overview(lv_obj_t *body) {
    const int w = screen_w();
    const int pad = ui_px(20);
    const int gap = ui_px(12);
    const int tile_w = (w - pad * 2 - gap * 3) / 4;
    const int tile_h = ui_px(kOverviewTileH);
    const int top = -g_scroll;  // 容器内的相对坐标,负多少就是往下滚了多少

    struct Item {
        const char *label;
        std::string value;
    };
    const Item items[8] = {
        {"累计时长", format_reading_span((long long)stats::total_ms())},
        {"今日", format_reading_span((long long)stats::today_ms())},
        {"近 7 天", format_reading_span((long long)stats::recent_ms(7))},
        {"近 30 天", format_reading_span((long long)stats::recent_ms(30))},
        {"连续达标", count_label(stats::current_streak_days(), "天")},
        {"最长连续", count_label(stats::max_streak_days(), "天")},
        {"达标天数", count_label(stats::goal_days(), "天")},
        {"读完", count_label(stats::books_finished(), "本")},
    };
    for(int i = 0; i < 8; ++i) {
        const int col = i % 4, row = i / 4;
        const int x = pad + (tile_w + gap) * col;
        const int y = top + (tile_h + gap) * row;
        tile(body, x, y, tile_w, tile_h, items[i].label, items[i].value,
             i < 4 ? g_theme.accent : g_theme.fg);
    }

    const int list_top = top + overview_list_off();
    if(g_book_order.empty()) {
        lv_obj_t *hint = ui_kit::label(body, "还没有阅读记录。打开一本书读上一会儿,这里就有数了。",
                                       g_theme.muted);
        lv_obj_set_pos(hint, pad, list_top + ui_px(12));
        return;
    }

    // 列表自己不滚(传进去的是「行全放得下」),整页滚起来之后行是滚进来的。
    // 命中框是挂在 body 上的、按 body 内的相对坐标算,得先补回 body 的原点
    // (content_top)再减掉整页的平移量,才是屏幕坐标。
    g_book_model.clamp((int)g_book_order.size());
    ui_kit::set_hit_offset_y(content_top() + top);
    ui_list::draw(body, g_book_model, list_top, body_h(), open_book_detail);
    ui_kit::set_hit_offset_y(0);
}

void draw_book_detail(lv_obj_t *layer) {
    const int pad = ui_px(20);
    const int w = screen_w();
    const int top = content_top();

    const stats::BookStat *book = stats::find_book(g_detail_path);
    if(book == nullptr) {
        lv_obj_t *hint = ui_kit::label(layer, "这本书的记录不在了。", g_theme.muted);
        lv_obj_set_pos(hint, pad, top);
        return;
    }

    lv_obj_t *title = ui_kit::label(layer, utf8_truncate(book->title, 24), g_theme.heading);
    lv_obj_set_pos(title, pad, top);
    lv_obj_set_width(title, w - pad * 2);
    lv_obj_set_height(title, ui_line_h());  // 高度不钉住,LONG_DOT 会折行而不是截断
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);

    std::string line = "累计 " + format_reading_span((long long)book->total_ms);
    if(book->sessions > 0) line += " · " + std::to_string(book->sessions) + " 次";
    line += " · 进度 " + std::to_string((int)book->last_pct) + "%";
    if(book->completed) line += " · 已读完";
    if(stats::clock_valid(book->last_read_at))
        line += " · 最近 " + format_date_ms((int64_t)book->last_read_at * 1000);
    lv_obj_t *sub = ui_kit::label(layer, line, g_theme.muted);
    lv_obj_set_pos(sub, pad, top + ui_line_h() + ui_px(4));
    lv_obj_set_width(sub, w - pad * 2);
    lv_obj_set_height(sub, ui_line_h());
    lv_label_set_long_mode(sub, LV_LABEL_LONG_DOT);

    const int list_top = top + (ui_line_h() + ui_px(4)) * 2 + ui_px(10);
    const int visible = ui_list::visible_rows(list_top, content_bottom() - ui_line_h() - ui_px(8));
    g_day_model.clamp(visible);
    ui_list::draw(layer, g_day_model, list_top, content_bottom() - ui_line_h() - ui_px(8),
                  [](int index) { (void)index; });

    lv_obj_t *hint = ui_kit::label(layer, "← → 每档 5 分钟 · Backspace 返回", g_theme.muted);
    lv_obj_set_pos(hint, pad, content_bottom() - ui_line_h() - ui_px(4));
}

void build_day_model() {
    g_day_model.rows.clear();
    g_day_model.title = "按天调整";
    const stats::BookStat *book = stats::find_book(g_detail_path);
    if(book == nullptr) return;
    // 新的日子排前面 —— 要调的总是最近那几天。
    for(size_t i = book->days.size(); i-- > 0;) {
        const stats::DayStat &d = book->days[i];
        ui_list::Row row;
        row.label = day_label(d.day, true) + "  周" + weekday_name(stats::weekday_from_ordinal(d.day));
        row.value = format_reading_span((long long)d.ms);
        g_day_model.rows.push_back(std::move(row));
    }
    if(g_day_model.rows.empty()) {
        g_day_model.title = "这本书还没有按天的记录";
    }
}

// ---------------------------------------------------------------- 热力图

constexpr int kHeatWeeks = 15;

// 格子的边长只按宽度定:竖向放不下就往下滚,格子大小反而稳定,不会因为字号一变
// 就忽大忽小。
int heat_cell() {
    return std::min((screen_w() - ui_px(20) * 2) / kHeatWeeks, ui_px(40));
}

// 头部一行、月份标签一行,然后才是格子 —— 这三样各占各的,不能再叠在一起。
int heat_grid_y() { return (ui_line_h() + ui_px(6)) * 2; }

int heat_content_h() { return heat_grid_y() + heat_cell() * 7 + ui_px(16) + ui_px(24); }

void draw_heatmap(lv_obj_t *body) {
    const int pad = ui_px(20);
    const int w = screen_w();
    const int top = -g_scroll;  // 容器内的相对坐标,负多少就是往下滚了多少
    const uint32_t today = stats::today_ordinal();

    if(today == 0) {
        lv_obj_t *hint =
            ui_kit::label(body, "设备时间还没对上,热力图要等时钟准了才能画。", g_theme.muted);
        lv_obj_set_pos(hint, pad, top);
        return;
    }

    const int today_wd = stats::weekday_from_ordinal(today);
    const uint32_t first =
        today - (uint32_t)((kHeatWeeks - 1) * 7 + today_wd);  // 每列从周一开始

    const int cell = heat_cell();
    const int grid_w = cell * kHeatWeeks;
    const int grid_x = pad;
    const int grid_y = top + heat_grid_y();
    const uint64_t goal = (uint64_t)stats::goal_minutes() * 60000ull;

    uint64_t total = 0;
    for(int col = 0; col < kHeatWeeks; ++col) {
        for(int row = 0; row < 7; ++row) {
            const uint32_t day = first + (uint32_t)(col * 7 + row);
            if(day > today) continue;
            const stats::DayStat *d = stats::find_day(stats::reading_days(), day);
            const uint64_t ms = d ? d->ms : 0;
            total += ms;
            const int x = grid_x + col * cell + 1;
            const int y = grid_y + row * cell + 1;
            const int size = cell - 2;
            // 越接近目标越实。达标及以上顶格。
            int mix = 0;
            if(ms > 0) {
                if(ms >= goal) mix = 255;
                else mix = (int)(40 + ms * 215 / goal);
            }
            const lv_color_t fill =
                mix == 0 ? g_theme.bg : lv_color_mix(g_theme.accent, g_theme.bg, (uint8_t)mix);
            lv_obj_t *c = ui_kit::box(body, x, y, size, size, fill);
            lv_obj_set_style_border_width(c, 1, 0);
            lv_obj_set_style_border_color(c, day == today ? g_theme.fg : g_theme.muted, 0);
            // 格子够大就把「几号」写进去,不然光看色块看不出是哪天。
            if(size >= ui_px(26)) {
                int dy = 0;
                unsigned dm = 0, dd = 0;
                stats::date_from_ordinal(day, dy, dm, dd);
                lv_obj_t *n = ui_kit::label(body, std::to_string(dd), g_theme.fg);
                lv_obj_set_pos(n, x + ui_px(3), y + ui_px(2));
            }
        }
    }

    // 月份标签:某一列的周一进了新月份就在那一列上面写一下。这一行单独占一行,
    // 和头部的说明文字错开 —— 字号调大后两行叠在一起就糊成一团了。
    int last_month = 0;
    for(int col = 0; col < kHeatWeeks; ++col) {
        int y = 0;
        unsigned m = 0, d = 0;
        stats::date_from_ordinal(first + (uint32_t)(col * 7), y, m, d);
        if((int)m != last_month) {
            last_month = (int)m;
            lv_obj_t *l = ui_kit::label(body, std::to_string(m) + " 月", g_theme.muted);
            lv_obj_set_pos(l, grid_x + col * cell, grid_y - ui_line_h() - ui_px(6));
        }
    }

    char head[128];
    snprintf(head, sizeof(head), "近 %d 周 · 共 %s · 每日目标 %d 分钟", kHeatWeeks,
             format_reading_span((long long)total).c_str(), stats::goal_minutes());
    lv_obj_t *h = ui_kit::label(body, head, g_theme.heading);
    lv_obj_set_pos(h, grid_x, top);

    // 图例。
    const int ly = grid_y + cell * 7 + ui_px(16);
    lv_obj_t *legend = ui_kit::label(body, "少", g_theme.muted);
    lv_obj_set_pos(legend, grid_x, ly + ui_px(2));
    for(int i = 0; i < 5; ++i) {
        const int x = grid_x + ui_px(40) + i * (ui_px(22) + ui_px(4));
        const int mix = i == 0 ? 0 : (int)(40 + i * 215 / 4);
        ui_kit::box(body, x, ly, ui_px(22), ui_px(22),
                    mix == 0 ? g_theme.bg : lv_color_mix(g_theme.accent, g_theme.bg, (uint8_t)mix));
    }
    lv_obj_t *legend2 = ui_kit::label(body, "多(达标)", g_theme.muted);
    lv_obj_set_pos(legend2, grid_x + ui_px(40) + 5 * (ui_px(22) + ui_px(4)) + ui_px(4), ly + ui_px(2));
}

// ---------------------------------------------------------------- 画像

int prof_gap() { return ui_px(12); }
int prof_tile_h() { return ui_px(86); }
int prof_row_h() { return ui_px(28); }

// 和 draw_profile 的排版必须逐项对上 —— 少算一截就会滚不到底,多算一截底下空一块。
int profile_content_h() {
    int h = (prof_tile_h() + prof_gap()) * 2;      // 六张卡片
    h += ui_px(6) + ui_line_h() + ui_px(8);        // 「按星期分布」标题
    h += (prof_row_h() + ui_px(6)) * 7;            // 七根星期柱
    h += ui_px(10) + ui_line_h() + ui_px(8);       // 「近半年」标题
    h += (prof_row_h() + ui_px(6)) * 6;            // 六根月柱
    return h + ui_px(12);
}

// 这一页要往下滚的总高度。概览/热力图/画像是整页排的,另外两页是列表。
int content_h() {
    switch(g_pane) {
    case Pane::Overview: return overview_content_h();
    case Pane::Heatmap: return heat_content_h();
    case Pane::Profile: return profile_content_h();
    default: return 0;
    }
}

void clamp_scroll() {
    const int max_scroll = std::max(0, content_h() - body_h());
    if(g_scroll > max_scroll) g_scroll = max_scroll;
    if(g_scroll < 0) g_scroll = 0;
}

void draw_profile(lv_obj_t *body) {
    const int w = screen_w();
    const int pad = ui_px(20);
    const int gap = prof_gap();
    const int top = -g_scroll;
    const int tile_w = (w - pad * 2 - gap * 2) / 3;
    const int tile_h = prof_tile_h();

    const std::vector<stats::DayStat> &days = stats::reading_days();
    const std::vector<stats::DayStat> &log = stats::session_log();

    uint64_t days_total = 0;
    for(const stats::DayStat &d : days) days_total += d.ms;
    uint64_t log_total = 0;
    for(const stats::DayStat &d : log) log_total += d.ms;

    const uint64_t avg_day = days.empty() ? 0 : days_total / days.size();
    const uint64_t longest = log.empty()
                                 ? 0
                                 : std::max_element(log.begin(), log.end(),
                                                    [](const stats::DayStat &a, const stats::DayStat &b) {
                                                        return a.ms < b.ms;
                                                    })
                                       ->ms;

    struct Item {
        const char *label;
        std::string value;
    };
    const Item items[6] = {
        {"有记录的天数", count_label(days.size(), "天")},
        {"达标率", pct_label(stats::goal_days(), (uint64_t)days.size())},
        {"平均每天", format_reading_span((long long)avg_day)},
        {"最长单次", format_reading_span((long long)longest)},
        {"平均每次", format_reading_span((long long)(log.empty() ? 0 : log_total / log.size()))},
        {"书签", count_label(shelf::count_all_bookmarks(), "个")},
    };
    for(int i = 0; i < 6; ++i) {
        const int col = i % 3, row = i / 3;
        tile(body, pad + (tile_w + gap) * col, top + (tile_h + gap) * row, tile_w, tile_h,
             items[i].label, items[i].value, i < 3 ? g_theme.accent : g_theme.fg);
    }

    // 星期分布:哪一天读得多,一眼能看出来。
    int y = top + (tile_h + gap) * 2 + ui_px(6);
    section_title(body, pad, y, "按星期分布");
    y += ui_line_h() + ui_px(8);

    uint64_t by_weekday[7] = {0, 0, 0, 0, 0, 0, 0};
    for(const stats::DayStat &d : days) by_weekday[stats::weekday_from_ordinal(d.day)] += d.ms;
    uint64_t peak = 0;
    for(int i = 0; i < 7; ++i) peak = std::max(peak, by_weekday[i]);

    const int row_bar = prof_row_h();
    const int label_w = ui_px(60);
    const int bar_w = w - pad * 2 - label_w - ui_px(200);
    for(int i = 0; i < 7; ++i) {
        const int ry = y + (row_bar + ui_px(6)) * i;
        lv_obj_t *l = ui_kit::label(body, std::string("周") + weekday_name(i), g_theme.muted);
        lv_obj_set_pos(l, pad, ry + ui_px(2));
        bar_h(body, pad + label_w, ry, bar_w, row_bar,
              peak == 0 ? 0 : (int)(by_weekday[i] * 1000 / peak), g_theme.accent);
        lv_obj_t *v = ui_kit::label(body, format_reading_span((long long)by_weekday[i]), g_theme.fg);
        lv_obj_set_pos(v, pad + label_w + bar_w + ui_px(12), ry + ui_px(2));
    }

    // 近半年。一个月一行,看得见趋势。
    y += (row_bar + ui_px(6)) * 7 + ui_px(10);
    section_title(body, pad, y, "近半年");
    y += ui_line_h() + ui_px(8);

    int year = 0;
    unsigned month = 0, day = 0;
    const uint32_t today = stats::today_ordinal();
    if(today == 0) return;
    stats::date_from_ordinal(today, year, month, day);

    // 先把六个月的总量都算出来 —— 柱子要按最大的那根归一,边算边画就归一不了。
    uint64_t month_ms[6] = {0, 0, 0, 0, 0, 0};
    int month_year[6] = {0, 0, 0, 0, 0, 0};
    int month_no[6] = {0, 0, 0, 0, 0, 0};
    for(int i = 5; i >= 0; --i) {
        int my = year, mm = (int)month - i;
        while(mm < 1) {
            mm += 12;
            my--;
        }
        const uint32_t start = stats::ordinal_for_date(my, (unsigned)mm, 1);
        unsigned next_mm = (unsigned)mm + 1;
        int next_yy = my;
        if(next_mm > 12) {
            next_mm = 1;
            next_yy++;
        }
        const uint32_t end = stats::ordinal_for_date(next_yy, next_mm, 1) - 1;
        const int row = 5 - i;
        month_year[row] = my;
        month_no[row] = mm;
        if(start == 0) continue;
        for(const stats::DayStat &d : days)
            if(d.day >= start && d.day <= end) month_ms[row] += d.ms;
    }
    uint64_t peak_month = 0;
    for(int r = 0; r < 6; ++r) peak_month = std::max(peak_month, month_ms[r]);

    for(int r = 0; r < 6; ++r) {
        const int ry = y + (row_bar + ui_px(6)) * r;
        char label[16];
        snprintf(label, sizeof(label), "%04d-%02d", month_year[r], month_no[r]);
        lv_obj_t *l = ui_kit::label(body, label, g_theme.muted);
        lv_obj_set_pos(l, pad, ry + ui_px(2));
        bar_h(body, pad + label_w, ry, bar_w, row_bar,
              peak_month == 0 ? 0 : (int)(month_ms[r] * 1000 / peak_month), g_theme.fg);
        lv_obj_t *v = ui_kit::label(body, format_reading_span((long long)month_ms[r]), g_theme.fg);
        lv_obj_set_pos(v, pad + label_w + bar_w + ui_px(12), ry + ui_px(2));
    }
}

// ---------------------------------------------------------------- 成就

int ach_row_h() { return ui_px(96); }
int ach_visible_rows(int top, int bottom) {
    const int h = bottom - top - ui_px(40);
    return h > 0 ? h / ach_row_h() : 0;
}

void draw_achievements(lv_obj_t *layer) {
    const int pad = ui_px(20);
    const int w = screen_w();
    const int top = content_top();
    const int gap = ui_px(12);
    const int cell_w = (w - pad * 2 - gap) / 2;
    const int row_h = ach_row_h();

    const std::vector<achievements::View> views = achievements::views();
    char head[64];
    snprintf(head, sizeof(head), "已解锁 %d / %d", achievements::unlocked_count(),
             achievements::total_count());
    lv_obj_t *h = ui_kit::label(layer, head, g_theme.heading);
    lv_obj_set_pos(h, pad, top);

    const int rows = ((int)views.size() + 1) / 2;
    const int visible = ach_visible_rows(top, content_bottom());
    if(g_ach_scroll > rows - visible) g_ach_scroll = std::max(0, rows - visible);
    if(g_ach_scroll < 0) g_ach_scroll = 0;

    const int grid_y = top + ui_px(40);
    for(int r = 0; r < visible; ++r) {
        const int row = g_ach_scroll + r;
        for(int col = 0; col < 2; ++col) {
            const int idx = row * 2 + col;
            if(idx >= (int)views.size()) continue;
            const achievements::View &v = views[idx];
            const int x = pad + (cell_w + gap) * col;
            const int y = grid_y + row_h * r;

            lv_obj_t *box = ui_kit::box(layer, x, y + ui_px(2), cell_w, row_h - ui_px(8),
                                        g_theme.bg);
            lv_obj_set_style_border_width(box, 1, 0);
            lv_obj_set_style_border_color(box, v.unlocked ? g_theme.accent : g_theme.muted, 0);
            lv_obj_set_style_radius(box, ui_px(6), 0);

            lv_obj_t *t = ui_kit::label(layer, v.title, v.unlocked ? g_theme.accent : g_theme.muted);
            lv_obj_set_pos(t, x + ui_px(12), y + ui_px(10));
            lv_obj_set_width(t, cell_w - ui_px(24));
            lv_obj_set_height(t, ui_line_h());  // 高度不钉住,LONG_DOT 会折行而不是截断
            lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);

            lv_obj_t *d = ui_kit::label(layer, v.desc, g_theme.muted);
            lv_obj_set_pos(d, x + ui_px(12), y + ui_px(10) + ui_line_h());
            lv_obj_set_width(d, cell_w - ui_px(24));
            lv_obj_set_height(d, ui_line_h());
            lv_label_set_long_mode(d, LV_LABEL_LONG_DOT);

            const int bar_y = y + row_h - ui_px(28);
            const int bar_w = cell_w - ui_px(24) - ui_px(96);
            const uint64_t shown = std::min(v.progress, v.target);
            bar_h(layer, x + ui_px(12), bar_y, bar_w, ui_px(10),
                  v.target == 0 ? 0 : (int)(shown * 1000 / v.target),
                  v.unlocked ? g_theme.accent : g_theme.fg);

            char p[48];
            if(v.unlocked) snprintf(p, sizeof(p), "已解锁");
            else if(v.target >= 1000)
                snprintf(p, sizeof(p), "%s / %s", format_reading_span((long long)shown).c_str(),
                         format_reading_span((long long)v.target).c_str());
            else
                snprintf(p, sizeof(p), "%llu / %llu", (unsigned long long)shown,
                         (unsigned long long)v.target);
            lv_obj_t *pv = ui_kit::label(layer, p, v.unlocked ? g_theme.accent : g_theme.muted);
            lv_obj_set_pos(pv, x + ui_px(12) + bar_w + ui_px(6),
                           bar_y - (ui_line_h() - ui_px(10)) / 2);
            lv_obj_set_width(pv, ui_px(90));
            lv_obj_set_style_text_align(pv, LV_TEXT_ALIGN_RIGHT, 0);
        }
    }
}

}  // namespace

// ================================================================ 对外

void reload() {
    build_book_model();
    if(g_pane == Pane::BookDetail) build_day_model();
}

void draw(lv_obj_t *layer) {
    draw_strip(layer);
    switch(g_pane) {
    case Pane::Overview:
    case Pane::Heatmap:
    case Pane::Profile: {
        // 这三页整页顺着往下排,一屏放不下 —— 挂在 scroll_body 下按 g_scroll 平移,
        // 超出容器的那截由 LVGL 裁掉。
        clamp_scroll();
        lv_obj_t *body = scroll_body(layer);
        if(g_pane == Pane::Overview) draw_overview(body);
        else if(g_pane == Pane::Heatmap) draw_heatmap(body);
        else draw_profile(body);
        break;
    }
    case Pane::Achievements: draw_achievements(layer); break;
    case Pane::BookDetail: draw_book_detail(layer); break;
    }
}

bool key(int k) {
    if(g_pane == Pane::BookDetail) {
        if(k == 8 || k == 127 || k == 27) {
            g_pane = Pane::Overview;
            g_drag_px = 0;
            reload();
            app_invalidate();
            return true;
        }
        if(k == KEY_LEFT || k == KEY_RIGHT) {
            if(g_day_model.sel < 0 || g_day_model.sel >= (int)g_day_model.rows.size()) return true;
            const stats::BookStat *book = stats::find_book(g_detail_path);
            if(book == nullptr) return true;
            // 列表是倒着显示的(新的在前),所以下标要翻过来。
            const size_t idx = book->days.size() - 1 - (size_t)g_day_model.sel;
            if(idx >= book->days.size()) return true;
            const uint32_t day = book->days[idx].day;
            if(!stats::adjust_book_time(g_detail_path, day,
                                        k == KEY_RIGHT ? kAdjustStepMs : -kAdjustStepMs)) {
                ui_notice("那天没这么多时长可减");
            }
            build_day_model();
            app_invalidate();
            return true;
        }
        const int visible = ui_list::visible_rows(
            content_top() + (ui_line_h() + ui_px(4)) * 2 + ui_px(10),
            content_bottom() - ui_line_h() - ui_px(8));
        const int chosen = ui_list::key(g_day_model, k, visible);
        if(chosen == -2) return false;
        app_invalidate();
        return true;
    }

    if(k == '\t') {
        const int next = ((int)g_pane + 1) % kPaneCount;
        g_pane = (Pane)next;
        g_ach_scroll = 0;
        g_scroll = 0;
        g_drag_px = 0;
        reload();
        app_invalidate();
        return true;
    }

    // 热力图和画像是整页排的,上下键按行挪、翻页键按屏挪。
    if(g_pane == Pane::Heatmap || g_pane == Pane::Profile) {
        const int page = std::max(ui_line_h(), body_h() - ui_line_h());
        switch(k) {
        case KEY_UP: g_scroll -= ui_px(40); break;
        case KEY_DOWN: g_scroll += ui_px(40); break;
        case KEY_PAGE_UP: g_scroll -= page; break;
        case KEY_PAGE_DOWN: g_scroll += page; break;
        case KEY_HOME: g_scroll = 0; break;
        case KEY_END: g_scroll = 1 << 20; break;  // clamp_scroll 会夹回来
        default: return false;
        }
        clamp_scroll();
        app_invalidate();
        return true;
    }

    switch(g_pane) {
    case Pane::Overview: {
        if(k == '\n' || k == '\r' || k == KEY_LSHIFT_TAP) {
            open_book_detail(g_book_model.sel);
            return true;
        }
        switch(k) {
        case KEY_UP:
        case KEY_DOWN:
        case KEY_PAGE_UP:
        case KEY_PAGE_DOWN:
        case KEY_HOME:
        case KEY_END: break;
        default: return false;  // ←/→/Esc 交给上层切 tab
        }
        // 列表自己不滚:传「行全放得下」让它别动内部滚动,整页由 scroll_to_row 追
        // 光标。键盘和触屏两边动的是同一份 g_scroll,不会各滚各的。
        ui_list::key(g_book_model, k, (int)g_book_order.size() + 1);
        scroll_to_row(g_book_model.sel);
        app_invalidate();
        return true;
    }
    case Pane::Achievements: {
        if(k == KEY_UP) --g_ach_scroll;
        else if(k == KEY_DOWN) ++g_ach_scroll;
        else if(k == KEY_PAGE_UP) g_ach_scroll -= ach_visible_rows(content_top(), content_bottom());
        else if(k == KEY_PAGE_DOWN) g_ach_scroll += ach_visible_rows(content_top(), content_bottom());
        else if(k == KEY_HOME) g_ach_scroll = 0;
        else if(k == KEY_END) g_ach_scroll = 1 << 20;  // draw 里会夹回来
        else return false;
        if(g_ach_scroll < 0) g_ach_scroll = 0;
        app_invalidate();
        return true;
    }
    default:
        return false;
    }
}

// 手指往下拖(dy > 0)= 想看上边的内容,所以偏移一律往回减。概览/热力图/画像是整页
// 排的,直接挪像素;单本和成就那两页是列表,凑够一整行才动一格。
void drag(int dy) {
    if(dy == 0) return;

    if(g_pane == Pane::Overview || g_pane == Pane::Heatmap || g_pane == Pane::Profile) {
        g_drag_px = 0;
        g_scroll -= dy;
        clamp_scroll();
        return;
    }

    if(g_pane == Pane::BookDetail) {
        const int visible = ui_list::visible_rows(
            content_top() + (ui_line_h() + ui_px(4)) * 2 + ui_px(10),
            content_bottom() - ui_line_h() - ui_px(8));
        const int rows = take_rows(dy, ui_list::row_height());
        for(int i = 0; i < std::abs(rows); ++i)
            ui_list::key(g_day_model, rows > 0 ? KEY_UP : KEY_DOWN, visible);
        return;
    }

    // 成就那页是二维网格,一行一行地滚就够了。
    const int rows = take_rows(dy, ach_row_h());
    g_ach_scroll -= rows;
    if(g_ach_scroll < 0) g_ach_scroll = 0;
}

}  // namespace ui_stats
