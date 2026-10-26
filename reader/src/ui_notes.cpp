#include "ui_notes.h"

#include "annotations.h"
#include "app.h"
#include "file_util.h"
#include "key_codes.h"
#include "reader_page.h"
#include "shelf.h"
#include "settings.h"
#include "theme.h"
#include "ui.h"
#include "ui_edit.h"
#include "ui_kit.h"
#include "util.h"

#include <algorithm>
#include <string>
#include <vector>

namespace ui_notes {

namespace {

enum class Mode { List, Detail };

// 表上一行指着的那条划线。book_path + index 说了它是哪本书里第几条 —— 列表是每帧
// 从文件重扫出来的,存内容不如存位置,删掉重扫之后下标才对得上。
struct Entry {
    std::string book_path;
    int index = 0;  // 在 annotations::list(book_path) 里的下标
    int chapter = 0;
    int char_start = 0;
    int64_t at = 0;
    std::string snippet;
    std::string note;
};

// 列表里的一行:要么是一本书的分节标题,要么是一条划线。划线一条占两行 —— 上面
// 原文、下面笔记 —— 所以行高不再是统一的一个数,每行的顶点得先算出来。
struct Row {
    bool header = false;
    std::string text;   // 标题行:《书名》
    std::string value;  // 标题行右侧的「N 条」
    int entry = -1;     // 划线行在 g_entries 里的下标;标题行是 -1
};

std::vector<Entry> g_entries;
std::vector<Row> g_rows;
std::vector<int> g_row_y;  // 每行顶点(内容坐标),末尾多一个是内容总高
std::string g_title;

Mode g_mode = Mode::List;
int g_sel = 0;     // 光标落在第几行;永远指在划线行上,标题行跳过
int g_scroll = 0;  // 列表滚了多少像素
int g_detail = -1;      // 详情正看着的那条(g_entries 下标)
int g_detail_scroll = 0;
// 详情的内容高得画完一帧才知道(换行的实际高度量出来才有),先记着给下一帧夹范围。
int g_detail_h = 0;
bool g_loaded = false;

int screen_w() { return lv_display_get_horizontal_resolution(nullptr); }

// 一条划线两行:上行原文、下行笔记。
int header_h() { return ui_line_h() + ui_px(18); }
int entry_h() { return ui_line_h() * 2 + ui_px(14); }
int row_h_of(int row) { return g_rows[row].header ? header_h() : entry_h(); }

// 标题条占掉的那一行(左上角是「N 条 · M 本书」,右头是键位提示)。
int list_title_h() { return ui_line_h() + ui_px(20); }
int list_body_top() { return ui_home_top() + list_title_h(); }
int list_body_h() { return ui_home_bottom() - list_body_top(); }

int content_h() { return g_row_y.empty() ? 0 : g_row_y.back(); }

int first_entry_row() {
    for(size_t i = 0; i < g_rows.size(); ++i)
        if(!g_rows[i].header) return (int)i;
    return -1;
}

// 从 from 出发朝 dir 找最近的一条划线行。找不到保持原地。
int step_row(int from, int dir) {
    const int n = (int)g_rows.size();
    for(int i = from + dir; i >= 0 && i < n; i += dir)
        if(!g_rows[i].header) return i;
    return from;
}

int entry_of_row(int row) {
    if(row < 0 || row >= (int)g_rows.size()) return -1;
    return g_rows[row].entry;
}

// 一本书在表上的名字:书库相对路径去掉扩展名。和书架屏显示的是同一个名字(子目录
// 里的书也认得出是哪本),只是多了个书名号。
std::string book_label(const std::string &path) {
    const std::string norm = path_normalize(path);
    const std::string root = path_normalize(g_settings.library_dir());
    std::string rel;
    if(norm.size() > root.size() + 1 && norm.compare(0, root.size(), root) == 0 &&
       norm[root.size()] == '/')
        rel = norm.substr(root.size() + 1);
    else
        rel = path_basename(norm);  // 书库外面的(用 --read 打开过的)
    const std::string ext = path_ext(rel);
    if(!ext.empty()) rel.resize(rel.size() - ext.size());
    return rel;
}

void clamp_scroll() {
    const int max_scroll = std::max(0, content_h() - list_body_h());
    if(g_scroll > max_scroll) g_scroll = max_scroll;
    if(g_scroll < 0) g_scroll = 0;
}

// 光标挪到看不见的地方时把列表跟过去。
void ensure_visible() {
    if(g_rows.empty()) {
        g_scroll = 0;
        return;
    }
    const int y0 = g_row_y[g_sel];
    const int y1 = g_row_y[g_sel + 1];
    if(y0 - g_scroll < 0) g_scroll = y0;
    else if(y1 - g_scroll > list_body_h()) g_scroll = y1 - list_body_h();
    clamp_scroll();
}

// 光标只能落在划线上。落到分节标题上就往两边找最近的一条。
void set_sel_row(int row) {
    const int n = (int)g_rows.size();
    if(n == 0) {
        g_sel = 0;
        g_scroll = 0;
        return;
    }
    if(row < 0) row = 0;
    if(row >= n) row = n - 1;
    g_sel = row;
    if(g_rows[g_sel].header) {
        const int next = step_row(g_sel, +1);
        if(next != g_sel) g_sel = next;
        else {
            const int prev = step_row(g_sel, -1);
            if(prev != g_sel) g_sel = prev;
        }
    }
    ensure_visible();
}

// ---------------------------------------------------------------- 详情

int detail_body_top() { return ui_home_top() + ui_line_h() + ui_px(20); }
int detail_body_bottom() { return ui_home_bottom() - ui_line_h() - ui_px(8); }
int detail_body_h() { return detail_body_bottom() - detail_body_top(); }

void clamp_detail() {
    const int max_scroll = std::max(0, g_detail_h - detail_body_h());
    if(g_detail_scroll > max_scroll) g_detail_scroll = max_scroll;
    if(g_detail_scroll < 0) g_detail_scroll = 0;
}

// 按「哪本书的第几条」找回一条划线的下标。scan() 之后 g_entries 整个换掉,下标
// 不能直接接着用 —— 得按这两个字段认。
int find_entry(const std::string &book_path, int index) {
    for(size_t i = 0; i < g_entries.size(); ++i)
        if(g_entries[i].index == index && g_entries[i].book_path == book_path) return (int)i;
    return -1;
}

// 跳到那条划线上。同一本书已经开着的时候也要真挪过去 —— 这一屏点一条就是「带
// 我去看看当时划的是哪儿」,只是切回阅读页留在原地没有意义。
void jump_to_mark() {
    if(g_detail < 0 || g_detail >= (int)g_entries.size()) return;
    const Entry &e = g_entries[g_detail];
    // 打不开的话 ui_open_reader_at 自己会弹提示,这里不重复。
    ui_open_reader_at(e.book_path, e.chapter, e.char_start);
}

void open_detail(int row) {
    const int e = entry_of_row(row);
    if(e < 0) return;
    g_sel = row;  // 详情里的 e/d 是对着这一行的;点进来的行未必是光标那行
    g_detail = e;
    g_detail_scroll = 0;
    g_detail_h = 0;
    g_mode = Mode::Detail;
    app_invalidate();
}

// ---------------------------------------------------------------- 重扫

// 重扫。整屏只有这一处读盘。
void scan() {
    g_loaded = true;
    g_entries.clear();
    g_rows.clear();
    g_row_y.clear();

    // 库里递归收到的书,加上最近在读里那些 —— 后者可能是书库外面的。去重按路径。
    std::vector<std::string> books = shelf::all_books();
    for(const shelf::Recent &r : shelf::recents())
        if(std::find(books.begin(), books.end(), r.path) == books.end()) books.push_back(r.path);

    struct Group {
        std::string path;
        std::vector<Entry> marks;
        int64_t newest = 0;
    };
    std::vector<Group> groups;
    for(const std::string &book : books) {
        const std::vector<annotations::Mark> marks = annotations::list(book);
        if(marks.empty()) continue;
        Group group;
        group.path = book;
        for(size_t i = 0; i < marks.size(); ++i) {
            Entry e;
            e.book_path = book;
            e.index = (int)i;
            e.chapter = marks[i].chapter;
            e.char_start = marks[i].char_start;
            e.at = marks[i].at;
            e.snippet = marks[i].snippet;
            e.note = marks[i].note;
            group.newest = std::max(group.newest, marks[i].at);
            group.marks.push_back(std::move(e));
        }
        // 书里按位置排 —— 翻这本书的那一段就是在按顺序回看。
        std::stable_sort(group.marks.begin(), group.marks.end(),
                         [](const Entry &a, const Entry &b) {
                             if(a.chapter != b.chapter) return a.chapter < b.chapter;
                             return a.char_start < b.char_start;
                         });
        groups.push_back(std::move(group));
    }
    // 书按最近划的一条倒序 —— 刚合上的那本排在最上面。
    std::stable_sort(groups.begin(), groups.end(),
                     [](const Group &a, const Group &b) { return a.newest > b.newest; });

    int total = 0;
    for(const Group &group : groups) {
        Row head;
        head.header = true;
        head.text = "《" + book_label(group.path) + "》";
        head.value = std::to_string(group.marks.size()) + " 条";
        g_rows.push_back(std::move(head));

        for(const Entry &e : group.marks) {
            Row row;
            row.entry = (int)g_entries.size();
            g_rows.push_back(std::move(row));
            g_entries.push_back(e);
            ++total;
        }
    }

    // 每行的顶点先累出来:画的时候直接查,不用每帧再算一遍。
    int y = 0;
    for(size_t i = 0; i < g_rows.size(); ++i) {
        g_row_y.push_back(y);
        y += row_h_of((int)i);
    }
    g_row_y.push_back(y);

    g_title = std::to_string(total) + " 条 · " + std::to_string(groups.size()) + " 本书";

    // 重扫之后位置全变了,光标和滚动都归位。
    g_scroll = 0;
    g_sel = first_entry_row();
    if(g_sel < 0) g_sel = 0;
}

// ---------------------------------------------------------------- 改 / 删

void remove_row(int row) {
    const int e = entry_of_row(row);
    if(e < 0) return;
    const Entry entry = g_entries[e];  // 拷一份:重扫之后 g_entries 就换掉了
    if(!annotations::remove(entry.book_path, entry.index)) return;
    // 正开着这本书的话,canvas 上那条划线得跟着少一条。
    reader_page::invalidate();
    ui_notice("已删掉这条划线");
    scan();
    // 原来那格可能已经没了(那本书只剩这一条),set_sel_row 会挪到最近的一条上。
    set_sel_row(row);
    g_mode = Mode::List;  // 详情是在看这条,删掉了就没什么好看的了
    g_detail = -1;
    app_invalidate();
}

void edit_row(int row) {
    const int e = entry_of_row(row);
    if(e < 0) return;
    const std::string book = g_entries[e].book_path;
    const int index = g_entries[e].index;
    const bool from_detail = (g_mode == Mode::Detail);
    ui_edit::open("写点什么", g_entries[e].note,
                  [book, index, row, from_detail](bool ok, const std::string &text) {
                      if(!ok) {
                          app_invalidate();
                          return;
                      }
                      annotations::set_note(book, index, text);
                      ui_notice(text.empty() ? "笔记已清空" : "笔记已记下");
                      scan();
                      if(from_detail) {
                          // 详情还开着的话,得把那一条重新认回来(下标变了)。
                          g_detail = find_entry(book, index);
                          if(g_detail < 0) g_mode = Mode::List;
                      } else {
                          set_sel_row(row);
                      }
                      app_invalidate();
                  });
}

// ---------------------------------------------------------------- 画

void draw_rows(lv_obj_t *body) {
    const int w = screen_w();
    const int pad = ui_px(20);
    const int h = list_body_h();

    // 行画在平移过的容器里,命中框得跟着补回容器的原点。
    ui_kit::set_hit_offset_y(list_body_top());
    for(size_t i = 0; i < g_rows.size(); ++i) {
        const int sy = g_row_y[i] - g_scroll;  // 容器里的坐标
        const int rh = row_h_of((int)i);
        if(sy >= h) break;
        if(sy + rh <= 0) continue;

        const Row &row = g_rows[i];
        if(row.header) {
            lv_obj_t *l = ui_kit::label(body, row.text, g_theme.heading);
            lv_obj_set_pos(l, pad, sy + ui_px(9));
            lv_obj_set_width(l, w - pad * 2 - ui_px(120));
            lv_obj_set_height(l, ui_line_h());  // 高度不钉住,LONG_DOT 就白写了(见下)
            lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
            lv_obj_t *v = ui_kit::label(body, row.value, g_theme.muted);
            lv_obj_align(v, LV_ALIGN_TOP_RIGHT, -pad, sy + ui_px(9));
            continue;
        }

        const bool sel = (int)i == g_sel;
        if(sel) ui_kit::box(body, 0, sy, w, rh, g_theme.fg);
        const Entry &e = g_entries[row.entry];

        // LONG_DOT 是按**对象高度**截的:只给宽度不给高度,LVGL 会把标签撑成折行
        // 之后的整块高,「截断」就变成了「折行」—— 多出来的那一行正好压在下一行
        // 文字上。凡是这一行装不下想用 … 收尾的,高度都得钉成一行。
        lv_obj_t *l1 = ui_kit::label(
            body, e.snippet.empty() ? std::string("（原文为空）") : e.snippet,
            sel ? g_theme.bg : g_theme.fg);
        lv_obj_set_pos(l1, pad, sy + ui_px(7));
        lv_obj_set_width(l1, w - pad * 2 - ui_px(120));
        lv_obj_set_height(l1, ui_line_h());
        lv_label_set_long_mode(l1, LV_LABEL_LONG_DOT);

        lv_obj_t *ch = ui_kit::label(body, "第 " + std::to_string(e.chapter + 1) + " 章",
                                     sel ? g_theme.bg : g_theme.muted);
        lv_obj_align(ch, LV_ALIGN_TOP_RIGHT, -pad, sy + ui_px(7));

        // 下一行:写过的笔记。没写过就摆一句灰字 —— 这一行空着会让人以为下面
        // 还有内容没显示出来。
        const bool has_note = !e.note.empty();
        lv_obj_t *l2 = ui_kit::label(body, has_note ? e.note : std::string("（没写笔记）"),
                                     sel ? g_theme.bg : (has_note ? g_theme.accent : g_theme.muted));
        lv_obj_set_pos(l2, pad, sy + ui_px(7) + ui_line_h());
        lv_obj_set_width(l2, w - pad * 2);
        lv_obj_set_height(l2, ui_line_h());
        lv_label_set_long_mode(l2, LV_LABEL_LONG_DOT);

        const int chosen = (int)i;
        ui_kit::hit(0, sy, w, sy + rh, [chosen] { open_detail(chosen); });
    }
    ui_kit::set_hit_offset_y(0);

    // 滚动条。放得下就不画。
    const int total_h = content_h();
    if(total_h > h && h > 0) {
        const int bar_h = std::max(ui_px(24), h * h / total_h);
        const int bar_y = (h - bar_h) * g_scroll / std::max(1, total_h - h);
        ui_kit::box(body, w - ui_px(5), bar_y, ui_px(3), bar_h, g_theme.muted);
    }
}

void draw_list(lv_obj_t *layer) {
    if(g_entries.empty()) {
        lv_obj_t *hint = ui_kit::label(
            layer, "还没有划线笔记。\n在书里长按选中一段字,就能划线、写笔记。", g_theme.muted);
        lv_obj_set_pos(hint, ui_px(20), ui_home_top() + ui_px(20));
        lv_obj_set_width(hint, screen_w() - ui_px(40));
        lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
        return;
    }

    clamp_scroll();

    lv_obj_t *title = ui_kit::label(layer, g_title, g_theme.heading);
    lv_obj_set_pos(title, ui_px(20), ui_home_top() + ui_px(10));
    // 界面字号调大之后这一行装不下两边,各占一半,谁也别盖住谁。
    lv_obj_set_width(title, screen_w() / 2 - ui_px(20));
    lv_obj_set_height(title, ui_line_h());
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    // 这几个键在界面上没有别的地方写出来,提示就摆在标题那一行的右头。
    lv_obj_t *hint = ui_kit::label(layer, "回车看详情 · e 改笔记 · d 删掉", g_theme.muted);
    lv_obj_align(hint, LV_ALIGN_TOP_RIGHT, -ui_px(20), ui_home_top() + ui_px(10));

    lv_obj_t *body = lv_obj_create(layer);
    lv_obj_remove_style_all(body);
    lv_obj_set_pos(body, 0, list_body_top());
    lv_obj_set_size(body, screen_w(), list_body_h());
    lv_obj_clear_flag(body, LV_OBJ_FLAG_SCROLLABLE);
    draw_rows(body);
}

// 详情:一张卡片的样子 —— 上面书名和章,中间原文和笔记(长了就滚),底下一行键位。
void draw_detail(lv_obj_t *layer) {
    if(g_detail < 0 || g_detail >= (int)g_entries.size()) {
        g_mode = Mode::List;
        draw_list(layer);
        return;
    }
    const Entry &e = g_entries[g_detail];
    const int pad = ui_px(20);
    const int w = screen_w();
    const int top = ui_home_top();
    const int bottom = ui_home_bottom();

    clamp_detail();

    lv_obj_t *title = ui_kit::label(layer, "《" + book_label(e.book_path) + "》", g_theme.heading);
    lv_obj_set_pos(title, pad, top);
    lv_obj_set_width(title, w - pad * 2 - ui_px(140));
    lv_obj_set_height(title, ui_line_h());
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    lv_obj_t *ch = ui_kit::label(layer, "第 " + std::to_string(e.chapter + 1) + " 章", g_theme.muted);
    lv_obj_align(ch, LV_ALIGN_TOP_RIGHT, -pad, top + ui_px(2));

    const int body_top = detail_body_top();
    ui_kit::box(layer, pad, body_top - ui_px(8), w - pad * 2, 1, g_theme.muted);

    lv_obj_t *body = lv_obj_create(layer);
    lv_obj_remove_style_all(body);
    lv_obj_set_pos(body, 0, body_top);
    lv_obj_set_size(body, w, detail_body_h());
    lv_obj_clear_flag(body, LV_OBJ_FLAG_SCROLLABLE);

    int y = -g_detail_scroll;
    auto section = [&](const char *head, const std::string &text, lv_color_t color) {
        lv_obj_t *h = ui_kit::label(body, head, g_theme.muted);
        lv_obj_set_pos(h, pad, y);
        y += ui_line_h() + ui_px(6);

        lv_obj_t *t = ui_kit::label(body, text, color);
        lv_obj_set_pos(t, pad, y);
        lv_obj_set_width(t, w - pad * 2);
        lv_label_set_long_mode(t, LV_LABEL_LONG_WRAP);
        // 折了行的实际高度只有量一次才知道,不量就会和下一节叠在一起。
        lv_obj_update_layout(t);
        y += lv_obj_get_height(t) + ui_px(18);
    };
    section("划线原文", e.snippet.empty() ? std::string("（原文为空）") : e.snippet, g_theme.fg);
    section("笔记", e.note.empty() ? std::string("（没写笔记。按 e 添一句。）") : e.note,
            e.note.empty() ? g_theme.muted : g_theme.accent);
    section("记于", format_time_ms(e.at * 1000), g_theme.muted);

    // 内容总高:给下一次 clamp_detail 用(这一帧是头一次画,量完才能算出来)。
    g_detail_h = y + g_detail_scroll + ui_px(8);

    lv_obj_t *hint =
        ui_kit::label(layer, "回车跳过去 · e 改笔记 · d 删掉 · Esc 返回", g_theme.muted);
    lv_obj_set_pos(hint, pad, bottom - ui_line_h() - ui_px(2));

    // 详情里没有别的可点的东西,整屏点一下就跟回车一样:跳过去。
    ui_kit::hit(0, top, w, bottom, [] { jump_to_mark(); });
}

bool detail_key(int k) {
    switch(k) {
    case '\n':
    case '\r':
    case KEY_LSHIFT_TAP:
        jump_to_mark();
        return true;
    case 27:  // Esc
    case 8:   // Backspace
    case 'q':
    case 'Q':
        g_mode = Mode::List;
        g_detail = -1;
        g_detail_scroll = 0;
        g_detail_h = 0;
        ensure_visible();
        return true;
    case 'e':
    case 'E':
        edit_row(g_sel);
        return true;
    case 'd':
    case 'D':
    case 127:  // Delete
        remove_row(g_sel);
        return true;
    case KEY_UP: g_detail_scroll -= ui_px(40); break;
    case KEY_DOWN: g_detail_scroll += ui_px(40); break;
    case KEY_PAGE_UP: g_detail_scroll -= std::max(ui_line_h(), detail_body_h() - ui_line_h()); break;
    case KEY_PAGE_DOWN: g_detail_scroll += std::max(ui_line_h(), detail_body_h() - ui_line_h()); break;
    case KEY_HOME: g_detail_scroll = 0; break;
    case KEY_END: g_detail_scroll = 1 << 20; break;  // clamp_detail 会夹回来
    default:
        // 详情是一整屏,别的键也一并吃掉 —— 不然左右键会把 tab 切走,人在看一条
        // 笔记的时候画面整个换掉最糊涂。
        return true;
    }
    clamp_detail();
    return true;
}

}  // namespace

void enter() {
    scan();
    g_mode = Mode::List;
    g_detail = -1;
    g_detail_scroll = 0;
    g_detail_h = 0;
}

void draw(lv_obj_t *layer) {
    if(!g_loaded) scan();
    if(g_mode == Mode::Detail) draw_detail(layer);
    else draw_list(layer);
}

bool key(int key) {
    if(g_entries.empty()) return false;  // 空屏上什么都别吃,左右还要切 tab

    if(g_mode == Mode::Detail) return detail_key(key);

    switch(key) {
    case 'd':
    case 'D':
    case 127:  // Delete
        remove_row(g_sel);
        return true;
    case 'e':
    case 'E':
        edit_row(g_sel);
        return true;
    case '\n':
    case '\r':
    case KEY_LSHIFT_TAP:
        open_detail(g_sel);
        return true;
    default:
        break;
    }

    // 翻页按一屏能露出的条数挪。行高不齐,这里只是估个大概,不精确也无所谓。
    const int rh = entry_h() > 0 ? entry_h() : 1;
    const int page = std::max(1, list_body_h() / rh);
    switch(key) {
    case KEY_UP: set_sel_row(step_row(g_sel, -1)); break;
    case KEY_DOWN: set_sel_row(step_row(g_sel, +1)); break;
    case KEY_PAGE_UP:
        for(int i = 0; i < page; ++i) set_sel_row(step_row(g_sel, -1));
        break;
    case KEY_PAGE_DOWN:
        for(int i = 0; i < page; ++i) set_sel_row(step_row(g_sel, +1));
        break;
    case KEY_HOME: set_sel_row(first_entry_row()); break;
    case KEY_END:
        set_sel_row((int)g_rows.size() - 1);
        break;
    default:
        return false;  // Esc / 左右留给上层切 tab
    }
    app_invalidate();
    return true;
}

void drag(int dy) {
    if(dy == 0) return;
    // 手指往下拖(dy > 0)= 想看上边的内容,所以偏移一律往回减。
    if(g_mode == Mode::Detail) {
        g_detail_scroll -= dy;
        clamp_detail();
    } else {
        g_scroll -= dy;
        clamp_scroll();
    }
}

}  // namespace ui_notes
