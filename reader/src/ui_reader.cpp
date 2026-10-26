#include "ui_reader.h"

#include "achievements.h"
#include "annotations.h"
#include "app.h"
#include "key_codes.h"
#include "reader_page.h"
#include "shelf.h"
#include "theme.h"
#include "ui.h"
#include "ui_edit.h"
#include "ui_kit.h"
#include "ui_list.h"
#include "ui_settings.h"
#include "util.h"

#include <algorithm>
#include <ctime>
#include <functional>
#include <string>
#include <vector>

namespace ui_reader {

namespace {

enum class Mode { None, Menu, Toc, Bookmarks, Annotate };

enum MenuRow {
    kMenuToc = 0,
    kMenuProgress,
    kMenuBookmarks,
    kMenuAnnotate,
    kMenuSettings,
    kMenuClose,
    kMenuCount
};

Mode g_mode = Mode::None;
ui_list::Model g_model;
std::vector<int> g_toc_chapters;        // 和目录行对齐;不在正文里的给 -1
std::vector<int> g_bookmark_indices;    // 和书签行对齐(行 0 是「记下这一页」)
std::vector<int> g_annot_indices;       // 和划线行对齐

// 松手之后弹的那条菜单。要加一项就在这儿加一行,别忘了一并改 select_key 里左右挪
// 光标那两处用的 kSelectActionCount。
enum SelectAction { kSelectHighlight = 0, kSelectNote, kSelectCancel, kSelectActionCount };
const char *const kSelectActions[kSelectActionCount] = {"划线", "划线并写笔记", "取消"};

// 点在一条已经存下的划线上时弹的那条。这一段已经划过了,能做的只剩「给它添句话」
// 和「不要了」—— 「划线」那一档在这儿没有意义。
enum MarkAction { kMarkNote = 0, kMarkDelete, kMarkCancel, kMarkActionCount };

// 菜单指着哪一条。index 是 annotations::list(当前书) 里的下标 —— 划线的身份就是
// 它在表里的位置,别的地方(「笔记」那一屏)删掉之后这个下标会失效,所以用之前一律
// 重新读一遍表核对。
struct MarkMenu {
    bool open = false;
    int index = -1;
    bool has_note = false;  // 有笔记的话那一档叫「编辑笔记」
    int action = kMarkNote;
};
MarkMenu g_mark;

// 选字。锚点是不动的那一头,焦点是跟着手指/光标走的那一头,谁在前后由位置决定,
// 所以两个端点分开存、每次改动重排一遍。
struct Selection {
    bool active = false;  // 手指还按着(键盘选字时也是 true)
    bool menu = false;    // 松手了,正弹菜单等选择
    // 编辑器开着:这一头已经定了,只是还没落盘。选区照旧画着,让人看得见是在给
    // 哪一段写笔记 —— 但菜单不能再弹(那会变成「给还没写的那条划线选动作」)。
    bool frozen = false;
    int chapter = -1;     // 锚点在哪一章
    int anchor = -1;      // 章内字符偏移
    int focus = -1;
    int lo = 0, hi = 0;   // 排序后的区间
    int action = kSelectHighlight;
};
Selection g_sel;

bool selecting() { return g_sel.active || g_sel.menu || g_sel.frozen; }

void clear_selection() {
    g_sel = Selection{};
    app_invalidate();
}

void refresh_bounds() {
    if(g_sel.anchor < 0 || g_sel.focus < 0) {
        g_sel.lo = g_sel.hi = 0;
        return;
    }
    g_sel.lo = g_sel.anchor < g_sel.focus ? g_sel.anchor : g_sel.focus;
    g_sel.hi = g_sel.anchor < g_sel.focus ? g_sel.focus : g_sel.anchor;
}

int screen_h() { return lv_display_get_vertical_resolution(nullptr); }
int screen_w() { return lv_display_get_horizontal_resolution(nullptr); }

// 浮层占满状态栏以下的整块屏。目录可能很长,给足高度。
int panel_top() {
    const int bar = reader_page::bar_height();
    return bar > 0 ? bar : 0;
}
int panel_bottom() { return screen_h(); }

std::string chapter_label(int chapter) {
    if(chapter < 0) return "";
    return "第 " + std::to_string(chapter + 1) + " 章";
}

// 把当前选区存成一条划线笔记。note 空着就是只划线。snippet 在这一刻抄下来存进
// 笔记文件 —— 列表要直接显示它,不能指望重排之后再回正文里取那一段。
void save_mark(const std::string &note) {
    const int chapter = g_sel.chapter;
    const int lo = g_sel.lo, hi = g_sel.hi;
    g_sel = Selection{};
    if(chapter < 0 || hi < lo) {
        app_invalidate();
        return;
    }
    annotations::add(reader_page::path(), chapter, lo, hi - lo + 1,
                     reader_page::text_range(lo, hi), note);
    // 划线和正文一样烤进 canvas:重画一遍当前页就带上了,不用每帧再叠一层方块。
    reader_page::invalidate();
    ui_notice(note.empty() ? "已划线" : "已划线并记下笔记");
    app_invalidate();
}

// 「划线并写笔记」:选区先钉住(编辑器底下还画着那几个方块),等编辑器的结果回来
// 才真的落盘。
void open_note_editor() {
    g_sel.menu = false;
    g_sel.frozen = true;
    app_invalidate();
    ui_edit::open("写点什么", std::string(), [](bool ok, const std::string &text) {
        g_sel.frozen = false;
        // 写完又退出去(没按回车)的,当只划线算:这一段是他特意选中的,菜单里本来
        // 就有「取消」那一档 —— 他挑的是写笔记,退出来只是不写了,划线还是要的。
        save_mark(ok ? text : std::string());
    });
}

void choose_select(int index) {
    if(!g_sel.menu) return;
    if(index == kSelectHighlight) {
        save_mark(std::string());
        return;
    }
    if(index == kSelectNote) {
        open_note_editor();
        return;
    }
    clear_selection();
}

// 拖动中的选区画在顶层,半透明 —— 底下的字还得看得见,这正是它不能像已保存的划线
// 那样烤进 canvas 的原因(另一个原因是每动一下就重画整页太贵)。
void draw_selection(lv_obj_t *layer) {
    if(g_sel.anchor < 0 || g_sel.focus < 0) return;
    // 格子是 canvas 坐标,canvas 挂在状态栏底下 —— 画到屏幕上要加回这一条。
    const int bar = reader_page::bar_height();
    for(const reader::CharRect &r : reader_page::char_rects(g_sel.lo, g_sel.hi))
        ui_kit::box(layer, r.x, bar + r.y, r.w, r.h, g_theme.accent, LV_OPA_50);
}

// 贴着一段文字下沿的一排按钮,底下放不下就翻到上沿去 —— 不盖住刚选中的那几句,
// 不然点之前根本看不到自己选的是什么。选完字那一排和点中已有划线那一排共用这一份
// 排版,差别只在按钮上的字和选中之后干什么。
void draw_action_bar(lv_obj_t *layer, const std::vector<reader::CharRect> &rects,
                     const std::vector<std::string> &labels, int sel,
                     const std::function<void(int)> &on_pick) {
    const int count = (int)labels.size();
    if(count <= 0) return;
    const int w = screen_w();
    const int h = ui_line_h() + ui_px(16);
    const int bar = reader_page::bar_height();

    int y = bar + ui_px(8);
    if(!rects.empty()) {
        y = bar + rects.back().y + rects.back().h + ui_px(6);
        if(y > screen_h() - h - ui_px(8)) y = bar + rects.front().y - h - ui_px(6);
    }
    if(y < bar + ui_px(4)) y = bar + ui_px(4);
    if(y > screen_h() - h) y = screen_h() - h;

    ui_kit::box(layer, 0, y, w, h, g_theme.bg);
    ui_kit::box(layer, 0, y, w, 1, g_theme.muted);

    const int bw = w / count;
    for(int i = 0; i < count; ++i) {
        const int x0 = i * bw;
        const int x1 = i + 1 == count ? w : x0 + bw;
        if(i > 0) ui_kit::box(layer, x0, y + ui_px(4), 1, h - ui_px(8), g_theme.muted);
        const bool is_sel = i == sel;
        if(is_sel) ui_kit::box(layer, x0, y, x1 - x0, h, g_theme.fg);
        lv_obj_t *text = ui_kit::label(layer, labels[i], is_sel ? g_theme.bg : g_theme.fg);
        lv_obj_set_pos(text, x0, y + ui_px(8));
        lv_obj_set_width(text, x1 - x0);
        lv_label_set_long_mode(text, LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_align(text, LV_TEXT_ALIGN_CENTER, 0);
        ui_kit::hit(x0, y, x1, y + h, [on_pick, i] { on_pick(i); });
    }
}

void draw_select_menu(lv_obj_t *layer) {
    draw_action_bar(layer, reader_page::char_rects(g_sel.lo, g_sel.hi),
                    std::vector<std::string>(kSelectActions,
                                             kSelectActions + kSelectActionCount),
                    g_sel.action, choose_select);
}

void close_mark_menu() {
    g_mark = MarkMenu{};
    app_invalidate();
}

// 给这条划线补写(或改写)笔记。编辑器带出原来那句 —— 只是想改个错字的话不用重打。
void open_mark_note_editor(int index) {
    const std::vector<annotations::Mark> marks = annotations::list(reader_page::path());
    if(index < 0 || index >= (int)marks.size()) {
        close_mark_menu();
        return;
    }
    const std::string book = reader_page::path();
    const std::string note = marks[index].note;
    close_mark_menu();
    ui_edit::open("写点什么", note, [book, index](bool ok, const std::string &text) {
        // 退出去(没按回车)就当没动过:划线本来就在,不清也不改。
        if(!ok) {
            app_invalidate();
            return;
        }
        annotations::set_note(book, index, text);
        ui_notice(text.empty() ? "笔记已清空" : "笔记已记下");
        app_invalidate();
    });
}

void delete_mark(int index) {
    const std::string book = reader_page::path();
    close_mark_menu();
    if(annotations::remove(book, index)) {
        // 划线是烤进 canvas 的:删掉之后当前页得重画一遍才看得出少了一条。
        reader_page::invalidate();
        ui_notice("已删掉这条划线");
    }
    app_invalidate();
}

void choose_mark(int index) {
    if(!g_mark.open) return;
    const int at = g_mark.index;
    if(index == kMarkNote) {
        open_mark_note_editor(at);
        return;
    }
    if(index == kMarkDelete) {
        delete_mark(at);
        return;
    }
    close_mark_menu();
}

void draw_mark_menu(lv_obj_t *layer) {
    if(!g_mark.open) return;
    // 菜单要贴着这条划线画,所以得拿到它的外框。下标可能已经失效(别处删了),那时
    // 就不贴了,按钮照样弹在顶上 —— 至少能把它关掉。
    const std::vector<annotations::Mark> marks = annotations::list(reader_page::path());
    std::vector<reader::CharRect> rects;
    if(g_mark.index >= 0 && g_mark.index < (int)marks.size()) {
        const annotations::Mark &m = marks[g_mark.index];
        rects = reader_page::char_rects(m.char_start, m.char_start + m.char_len - 1);
    }
    const std::vector<std::string> labels = {g_mark.has_note ? "编辑笔记" : "补充笔记",
                                             "删除划线", "取消"};
    draw_action_bar(layer, rects, labels, g_mark.action, choose_mark);
}

void open_mark_menu(int index) {
    const std::vector<annotations::Mark> marks = annotations::list(reader_page::path());
    if(index < 0 || index >= (int)marks.size()) return;
    g_mark.open = true;
    g_mark.index = index;
    g_mark.has_note = !marks[index].note.empty();
    g_mark.action = kMarkNote;
    app_invalidate();
}

// 点正文里的脚注/校注标记弹的那张注文卡片。
//
// 正文里那个标记本体很小(上标,二十来像素),命中区在 draw() 里比外框放宽一点,
// 但外观不动 —— 用户要的就是「保持原样」。注文里的反链标记(如「〔一〕」)是
// LVGL 排的版、拿不到逐字坐标,所以把它单独做成一个控件来点:这是「点注文里的
// 反链标记跳回正文」唯一能落地的做法。
struct NoteCard {
    bool open = false;
    std::string marker;   // 注文自己的标记,如 "〔一〕";空 = 锚点直接开在块元素上
    std::string body;
    int back_char = -1;   // 回指锚点在本章的字符偏移;-1 = 这条注没有回指
    int anchor_y = 0;     // 触发它的那个标记在屏幕上的 y,决定卡片弹上还是弹下
    int scroll = 0;       // 正文滚了多少像素
    int content_h = 0;    // 上一帧量出来的正文总高(收住滚动用)
    int view_h = 0;       // 上一帧正文可视区的高
    int x = 0, y = 0, w = 0, h = 0;  // 上一帧卡片占的方框(注册命中区用)
};
NoteCard g_note;

void close_note() {
    g_note = NoteCard{};
    app_invalidate();
}

void open_note(const std::string &fragment, int anchor_y) {
    const reader_page::Note note = reader_page::note_text(fragment);
    // 锚点解得出来但注文抄不出来(章节坏了之类)就当这一下没点到:安静地什么都不做,
    // 别弹一张空卡片。点不到不该顺手翻页。
    if(!note.found) return;
    g_note = NoteCard{};
    g_note.open = true;
    g_note.marker = note.marker;
    g_note.body = note.body;
    g_note.back_char = note.back_char;
    g_note.anchor_y = anchor_y;
    app_invalidate();
}

// 点注文里的反链标记(或没有标记时点整张卡片):跳回正文那个标记处并关掉。
void note_jump_back() {
    const int at = g_note.back_char;
    const int chapter = reader_page::chapter_index();
    close_note();
    if(at >= 0) reader_page::goto_char(chapter, at);
}

void draw_note_card(lv_obj_t *layer) {
    if(!g_note.open) return;
    const int w = screen_w();
    const int bar = reader_page::bar_height();
    const int pad = ui_px(16);
    const int gap = ui_px(6);
    const int line = ui_line_h();
    const int hint_h = line + ui_px(8);
    const int panel_h = screen_h() - bar;
    const int card_w = w - pad * 2;
    const int inner_w = card_w - pad * 2;
    const int max_h = panel_h * 65 / 100;

    // marker 那一行(没有就不占高度)。
    const int marker_h = g_note.marker.empty() ? 0 : line + gap;

    // 正文放进一个裁切容器里,超出卡片的部分靠滚动看。先量折行之后的实际高度
    // —— 不量就不知道卡片该多高(和 ui_notes 的详情卡片一个道理)。
    lv_obj_t *clip = lv_obj_create(layer);
    lv_obj_remove_style_all(clip);
    lv_obj_set_width(clip, inner_w);
    lv_obj_clear_flag(clip, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *body = ui_kit::label(clip, g_note.body, g_theme.fg);
    lv_obj_set_pos(body, 0, 0);
    lv_obj_set_width(body, inner_w);
    lv_label_set_long_mode(body, LV_LABEL_LONG_WRAP);
    lv_obj_update_layout(body);
    const int body_full = (int)lv_obj_get_height(body);

    int card_h = pad * 2 + marker_h + body_full + hint_h;
    if(card_h > max_h) card_h = max_h;
    if(card_h < pad * 2 + marker_h + hint_h + line) card_h = pad * 2 + marker_h + hint_h + line;
    const int body_view = card_h - pad * 2 - marker_h - hint_h;

    // 位置:标记落在下半屏就弹上面,否则弹下面 —— 贴着文字、别盖住触发它的那个
    // 标记(和 draw_action_bar 一个套路)。
    int y = g_note.anchor_y > bar + panel_h / 2 ? bar + ui_px(10)
                                                : screen_h() - ui_px(10) - card_h;
    if(y + card_h > screen_h() - ui_px(6)) y = screen_h() - ui_px(6) - card_h;
    if(y < bar + ui_px(6)) y = bar + ui_px(6);

    g_note.x = pad;
    g_note.y = y;
    g_note.w = card_w;
    g_note.h = card_h;
    g_note.content_h = body_full;
    g_note.view_h = body_view > 0 ? body_view : 0;
    const int max_scroll = g_note.content_h - g_note.view_h;
    if(g_note.scroll > max_scroll) g_note.scroll = max_scroll > 0 ? max_scroll : 0;
    if(g_note.scroll < 0) g_note.scroll = 0;

    ui_kit::box(layer, pad, y, card_w, card_h, g_theme.bg);
    ui_kit::box(layer, pad, y, card_w, 2, g_theme.accent);
    ui_kit::box(layer, pad, y + card_h - 1, card_w, 1, g_theme.muted);
    // 铺底的那块是不透明的,而它只能等正文量完高度、卡片位置定了之后才画得出来,
    // 于是必然建在 clip 之后 —— LVGL 后建的画在上层,正文会被整个盖掉(只剩 marker
    // 和提示行,因为那两个建得更晚)。把正文提回最上层。
    lv_obj_move_to_index(clip, -1);

    // 命中区先铺接住的、再叠自己赢的(命中表从后往前扫):
    //   卡片本体吞掉点击(点在注文上不该关掉)→ 没有标记时整张卡片就是回正文的入口
    //   → 有标记时那一行才是入口。
    ui_kit::hit(pad, y, pad + card_w, y + card_h, [] {});
    if(g_note.back_char >= 0 && g_note.marker.empty())
        ui_kit::hit(pad, y, pad + card_w, y + card_h, [] { note_jump_back(); });

    int inner_y = y + pad;
    if(!g_note.marker.empty()) {
        lv_obj_t *mk = ui_kit::label(layer, g_note.marker, g_theme.accent);
        lv_obj_set_pos(mk, pad + pad, inner_y);
        if(g_note.back_char >= 0) {
            // 标记那一行整条都算命中,不然那几个字太小点不准。
            ui_kit::hit(pad, inner_y - ui_px(4), pad + card_w, inner_y + marker_h,
                        [] { note_jump_back(); });
        }
        inner_y += marker_h;
    }

    lv_obj_set_pos(clip, pad + pad, inner_y);
    lv_obj_set_size(clip, inner_w, body_view);
    lv_obj_set_pos(body, 0, -g_note.scroll);

    const std::string hint = g_note.back_char >= 0
                                 ? (g_note.marker.empty() ? "Esc 关掉 · 点卡片回正文"
                                                          : "Esc 关掉 · 点" + g_note.marker + "回正文")
                                 : "Esc 关掉";
    lv_obj_t *hint_label = ui_kit::label(layer, hint, g_theme.muted);
    lv_obj_set_pos(hint_label, pad + pad, y + card_h - hint_h + ui_px(4));
    lv_obj_set_width(hint_label, inner_w);
    lv_label_set_long_mode(hint_label, LV_LABEL_LONG_DOT);
}

// 注文卡片开着时的按键。除了关和滚,别的键一律吃掉 —— 漏下去就会顺手翻一页。
bool note_key(int key) {
    if(!g_note.open) return false;
    switch(key) {
    case 27:
    case 'q':
    case 'Q':
        close_note();
        return true;
    case '\n':
    case '\r':
    case KEY_LSHIFT_TAP:
        note_jump_back();
        return true;
    case KEY_UP:
    case KEY_PAGE_UP:
        g_note.scroll -= ui_line_h();
        app_invalidate();
        return true;
    case KEY_DOWN:
    case KEY_PAGE_DOWN:
    case ' ':
        g_note.scroll += ui_line_h();
        app_invalidate();
        return true;
    default:
        return true;
    }
}

// 点在一条已经存下的划线上:弹菜单,而不是翻页。命中区就是那一段字在屏幕上的外框
// —— 和选字画的是同一份几何,所以画出来什么样、点得到的就是什么样。
void register_mark_hits() {
    const std::string book = reader_page::path();
    if(book.empty()) return;
    const int first = reader_page::page_first_char();
    const int last = reader_page::page_last_char();
    if(first < 0 || last < 0) return;  // 这一页还没排出来
    const int chapter = reader_page::chapter_index();
    const int bar = reader_page::bar_height();
    const std::vector<annotations::Mark> marks = annotations::list(book);
    for(size_t i = 0; i < marks.size(); ++i) {
        const annotations::Mark &m = marks[i];
        if(m.chapter != chapter || m.char_len <= 0) continue;
        // 一条划线可能从上一页就开始了:只认落在当前页上的那一段。
        const int lo = std::max(m.char_start, first);
        const int hi = std::min(m.char_start + m.char_len - 1, last);
        if(lo > hi) continue;
        const int index = (int)i;
        for(const reader::CharRect &r : reader_page::char_rects(lo, hi))
            ui_kit::hit(r.x, bar + r.y, r.x + r.w, bar + r.y + r.h,
                        [index] { open_mark_menu(index); });
    }
}

// 那个菜单开着时的按键。和选字菜单一个规矩:左右挪光标,回车选中,Esc 算了,别的键
// 一律吃掉 —— 漏下去就会顺手把正文翻一页。
bool mark_key(int key) {
    if(!g_mark.open) return false;
    switch(key) {
    case KEY_LEFT:
        g_mark.action = (g_mark.action + kMarkActionCount - 1) % kMarkActionCount;
        break;
    case KEY_RIGHT:
        g_mark.action = (g_mark.action + 1) % kMarkActionCount;
        break;
    case '\n':
    case '\r':
    case KEY_LSHIFT_TAP:
        choose_mark(g_mark.action);
        return true;
    case 27:
    case 'q':
    case 'Q':
        close_mark_menu();
        return true;
    default:
        break;
    }
    app_invalidate();
    return true;
}

// 键盘选字。光标从页首起步 —— 阅读页本来没有光标,凭空造一个「上次停在哪儿」不如
// 就从这一页的开头数起,方向键挪过去就是了。
void start_keyboard_selection() {
    const int first = reader_page::page_first_char();
    if(first < 0) {
        ui_notice("这一页还没排好");
        return;
    }
    g_sel = Selection{};
    g_sel.active = true;
    g_sel.chapter = reader_page::chapter_index();
    g_sel.anchor = first;
    g_sel.focus = first;
    refresh_bounds();
    app_invalidate();
}

// 选字模式下的按键,吃掉了返回 true。这时候方向键是挪光标/扩选,翻页、开菜单一律
// 让路 —— 不然一按左右就跑到别的页去,选区还留在原来那一章上。
bool select_key(int key) {
    if(g_sel.menu) {
        switch(key) {
        case KEY_LEFT:
            g_sel.action = (g_sel.action + kSelectActionCount - 1) % kSelectActionCount;
            break;
        case KEY_RIGHT:
            g_sel.action = (g_sel.action + 1) % kSelectActionCount;
            break;
        case '\n':
        case '\r':
        case KEY_LSHIFT_TAP:
            choose_select(g_sel.action);
            return true;
        case 27:
        case 'q':
        case 'Q':
            clear_selection();
            return true;
        default:
            break;
        }
        app_invalidate();
        return true;  // 菜单开着,别的键一律别漏到正文去
    }
    if(!g_sel.active) return false;

    if(key == 27 || key == 'q' || key == 'Q') {
        clear_selection();
        return true;
    }
    if(key == '\n' || key == '\r' || key == KEY_LSHIFT_TAP) {
        select_end();
        return true;
    }

    // 带 Shift 的是「把这一头拉过去」,不带的只是挪光标 —— 和文本编辑器一个规矩:
    // 不按 Shift 挪的时候锚点跟着走,再按 Shift 是从新位置开始选。
    const bool extend = key == KEY_SHIFT_LEFT || key == KEY_SHIFT_RIGHT ||
                        key == KEY_SHIFT_UP || key == KEY_SHIFT_DOWN;
    int next = -1;
    switch(key) {
    case KEY_LEFT:
    case KEY_SHIFT_LEFT:
        next = g_sel.focus - 1;
        break;
    case KEY_RIGHT:
    case KEY_SHIFT_RIGHT:
        next = g_sel.focus + 1;
        break;
    case KEY_UP:
    case KEY_SHIFT_UP:
        next = reader_page::char_line(g_sel.focus, -1);
        break;
    case KEY_DOWN:
    case KEY_SHIFT_DOWN:
        next = reader_page::char_line(g_sel.focus, +1);
        break;
    case KEY_HOME:
    case KEY_END:
        next = key == KEY_HOME ? reader_page::page_first_char() : reader_page::page_last_char();
        break;
    default:
        return true;
    }

    // 左右按字走,到页首/页尾就夹住。跨页扩选没做 —— 下一页的几何还没排出来。
    if(next >= 0 && key != KEY_UP && key != KEY_DOWN && key != KEY_SHIFT_UP &&
       key != KEY_SHIFT_DOWN) {
        const int first = reader_page::page_first_char();
        const int last = reader_page::page_last_char();
        if(first >= 0 && next < first) next = first;
        if(last >= 0 && next > last) next = last;
    }
    if(next < 0) next = g_sel.focus;  // 到头了(已经是第一行/最后一行)
    g_sel.focus = next;
    if(!extend) g_sel.anchor = next;
    refresh_bounds();
    app_invalidate();
    return true;
}

void build_menu() {
    g_model.rows.clear();
    g_model.title = reader_page::title();
    ui_list::Row row;

    row = {};
    row.label = "目录";
    const int chapters = reader_page::chapter_count();
    row.value = chapters > 0 ? std::to_string(chapters) + " 章" : "";
    g_model.rows.push_back(row);

    row = {};
    row.label = "进度";
    row.value = std::to_string(reader_page::percent()) + "%  ·  " +
                std::to_string(reader_page::chapter_index() + 1) + "/" +
                std::to_string(chapters) + " 章";
    g_model.rows.push_back(row);

    row = {};
    row.label = "书签";
    const size_t marks = shelf::bookmarks(reader_page::path()).size();
    row.value = marks > 0 ? std::to_string(marks) + " 个" : "";
    g_model.rows.push_back(row);

    row = {};
    row.label = "划线笔记";
    const size_t annots = annotations::list(reader_page::path()).size();
    row.value = annots > 0 ? std::to_string(annots) + " 条" : "";
    g_model.rows.push_back(row);

    row = {};
    row.label = "阅读设置";
    row.value = "字体 · 字号 · 行距 · 主题";
    g_model.rows.push_back(row);

    row = {};
    row.label = "收起菜单";
    g_model.rows.push_back(row);

    // 光标每次都从头开始。留着上一次的行号会让人一打开菜单就落在「书签」上,
    // 而「往下几下再回车」是按从头数配的动作,对不上。
    g_model.sel = 0;
    g_model.scroll = 0;
}

void build_toc() {
    g_model.rows.clear();
    g_model.title = "目录";
    g_toc_chapters.clear();
    const std::vector<reader_page::TocItem> toc = reader_page::toc();
    if(toc.empty()) {
        // 没有 nav/ncx 的 EPUB 不少见。这时按 spine 自己造一份目录,至少能跳章。
        for(int i = 0; i < reader_page::chapter_count(); ++i) {
            ui_list::Row row;
            row.label = "第 " + std::to_string(i + 1) + " 节";
            g_model.rows.push_back(row);
            g_toc_chapters.push_back(i);
        }
    } else {
        for(const reader_page::TocItem &item : toc) {
            ui_list::Row row;
            row.label = std::string((size_t)(item.depth > 0 ? item.depth : 0) * 2, ' ') +
                        (item.title.empty() ? std::string("（无标题）") : item.title);
            // 指向封面、版权页这些不在正文里的位置的条目跳不过去,画灰。
            row.enabled = item.chapter >= 0;
            g_model.rows.push_back(row);
            g_toc_chapters.push_back(item.chapter);
        }
    }
    // 打开目录时把光标落在正在读的那一章上。
    const int current = reader_page::chapter_index();
    g_model.sel = 0;
    for(size_t i = 0; i < g_toc_chapters.size(); ++i) {
        if(g_toc_chapters[i] <= current) g_model.sel = (int)i;
    }
    g_model.scroll = 0;
    g_model.clamp(ui_list::visible_rows(panel_top(), panel_bottom()));
}

void build_bookmarks() {
    g_model.rows.clear();
    g_model.title = "书签";
    g_bookmark_indices.clear();

    g_model.rows.push_back({"记下这一页", "第 " + std::to_string(reader_page::page_index() + 1) +
                                             " 页", true});
    g_bookmark_indices.push_back(-1);

    const std::vector<shelf::Bookmark> marks = shelf::bookmarks(reader_page::path());
    for(size_t i = 0; i < marks.size(); ++i) {
        ui_list::Row row;
        row.label = marks[i].label.empty() ? ("第 " + std::to_string(marks[i].chapter + 1) + " 章")
                                           : marks[i].label;
        row.value = format_time_ms(marks[i].at * 1000);
        g_model.rows.push_back(row);
        g_bookmark_indices.push_back((int)i);
    }
    g_model.sel = 0;
    g_model.scroll = 0;
}

void build_annotations() {
    g_model.rows.clear();
    g_model.title = "划线笔记";
    g_annot_indices.clear();

    const std::vector<annotations::Mark> marks = annotations::list(reader_page::path());
    for(size_t i = 0; i < marks.size(); ++i) {
        ui_list::Row row;
        // snippet 是记下时抄的那段原文 —— 重排之后正文里那几个字还在原处,这里不
        // 用回正文去取,列表直接显示。
        row.label = marks[i].snippet.empty() ? std::string("（原文为空）") : marks[i].snippet;
        // 次行优先显示笔记:那条是唯一在别处看不到的东西。没有笔记才退回「第几章
        // · 什么时候」。
        if(!marks[i].note.empty()) {
            row.value = marks[i].note;
        } else {
            row.value = "第 " + std::to_string(marks[i].chapter + 1) + " 章 · " +
                        format_time_ms(marks[i].at * 1000);
        }
        g_model.rows.push_back(row);
        g_annot_indices.push_back((int)i);
    }
    g_model.sel = 0;
    g_model.scroll = 0;
}

void open_mode(Mode mode) {
    g_mode = mode;
    switch(mode) {
    case Mode::Menu: build_menu(); break;
    case Mode::Toc: build_toc(); break;
    case Mode::Bookmarks: build_bookmarks(); break;
    case Mode::Annotate: build_annotations(); break;
    default: break;
    }
    app_invalidate();
}

void close_to_menu() {
    if(g_mode == Mode::Menu) g_mode = Mode::None;
    else open_mode(Mode::Menu);
    app_invalidate();
}

void choose_menu(int index) {
    switch(index) {
    case kMenuToc:
        open_mode(Mode::Toc);
        break;
    case kMenuProgress:
        // 只是看一眼进度,选中时左/右键能跳章。
        break;
    case kMenuBookmarks:
        open_mode(Mode::Bookmarks);
        break;
    case kMenuAnnotate:
        open_mode(Mode::Annotate);
        break;
    case kMenuSettings:
        ui_settings::open_overlay();
        app_invalidate();
        break;
    default:
        g_mode = Mode::None;
        app_invalidate();
        break;
    }
}

void choose_toc(int index) {
    if(index < 0 || index >= (int)g_toc_chapters.size()) return;
    const int chapter = g_toc_chapters[index];
    if(chapter < 0) return;
    if(!reader_page::goto_chapter(chapter)) ui_notice("这一章打不开");
    g_mode = Mode::None;
    app_invalidate();
}

void choose_bookmark(int index) {
    if(index < 0 || index >= (int)g_bookmark_indices.size()) return;
    const int mark = g_bookmark_indices[index];
    if(mark < 0) {
        const std::string label =
            "第 " + std::to_string(reader_page::chapter_index() + 1) + " 章 · 第 " +
            std::to_string(reader_page::page_index() + 1) + " 页";
        const size_t before = shelf::bookmarks(reader_page::path()).size();
        const int at = shelf::add_bookmark(reader_page::path(), reader_page::chapter_index(),
                                           reader_page::char_offset(), label);
        // 同一页再记一次只是把标签改掉,不该在成就里算成第二条新书签。
        if(at >= 0 && (size_t)at >= before) achievements::record_bookmark();
        ui_notice("书签已记下");
        build_bookmarks();
        app_invalidate();
        return;
    }
    const std::vector<shelf::Bookmark> marks = shelf::bookmarks(reader_page::path());
    if(mark >= (int)marks.size()) return;
    if(!reader_page::goto_char(marks[mark].chapter, marks[mark].char_offset))
        ui_notice("这个位置跳不过去");
    g_mode = Mode::None;
    app_invalidate();
}

void choose_annotation(int index) {
    if(index < 0 || index >= (int)g_annot_indices.size()) return;
    const std::vector<annotations::Mark> marks = annotations::list(reader_page::path());
    const int mark = g_annot_indices[index];
    if(mark < 0 || mark >= (int)marks.size()) return;
    if(!reader_page::goto_char(marks[mark].chapter, marks[mark].char_start))
        ui_notice("这个位置跳不过去");
    g_mode = Mode::None;
    app_invalidate();
}

void draw_status_bar(lv_obj_t *layer) {
    const int h = reader_page::bar_height();
    if(h <= 0) return;
    const int w = lv_display_get_horizontal_resolution(nullptr);
    ui_kit::box(layer, 0, 0, w, h, g_theme.bg);
    ui_kit::box(layer, 0, h, w, 1, g_theme.muted);

    lv_obj_t *title = ui_kit::label(layer, reader_page::title(), g_theme.heading);
    lv_obj_set_pos(title, ui_px(16), ui_px(6));
    lv_obj_set_width(title, w / 2);
    lv_obj_set_height(title, ui_line_h());  // 高度不钉住,LONG_DOT 会折行而不是截断
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);

    char clock[16] = "";
    time_t now = time(nullptr);
    struct tm tm {};
    if(localtime_r(&now, &tm)) snprintf(clock, sizeof(clock), "%02d:%02d", tm.tm_hour, tm.tm_min);

    char progress[80];
    snprintf(progress, sizeof(progress), "%d/%d 章 · %d/%d 页 · %d%% · %s",
             reader_page::chapter_index() + 1, reader_page::chapter_count(),
             reader_page::page_index() + 1, reader_page::page_count(), reader_page::percent(),
             clock);
    lv_obj_t *right = ui_kit::label(layer, progress, g_theme.muted);
    lv_obj_align(right, LV_ALIGN_TOP_RIGHT, -ui_px(16), ui_px(6));
}

}  // namespace

bool busy() {
    return g_mode != Mode::None || ui_settings::overlay_open() || selecting() ||
           ui_edit::active() || g_mark.open || g_note.open;
}

void draw(lv_obj_t *layer) {
    draw_status_bar(layer);

    // 左右半屏点按翻页。列表浮层自己有命中区(且只覆盖行,头部那一块没有),
    // 所以只在没开任何浮层时注册,免得点菜单标题把底下的正文翻掉。选字当中也不
    // 注册 —— 这时候点在正文上是「改选区」,不是翻页。
    if(g_mode == Mode::None && !ui_settings::overlay_open() && !selecting() && !g_mark.open &&
       !g_note.open) {
        const int top = panel_top();
        const int bottom = panel_bottom();
        if(bottom > top) {
            const int w = screen_w();
            const int mid = w / 2;
            ui_kit::hit(0, top, mid, bottom, [] { reader_page::prev_page(); });
            ui_kit::hit(mid, top, w, bottom, [] { reader_page::next_page(); });
            // 已存下的划线盖在翻页区之上:命中表从后往前扫,这几块排在后面,自己赢。
            register_mark_hits();
            // 同章脚注标记也盖在翻页区之上。标记本体只有二十来像素,命中区往外放宽
            // 一点给触屏留余量,外观不动。
            const int bar = reader_page::bar_height();
            const int pad = ui_px(4);
            for(const reader_page::Pin &pin : reader_page::page_links())
                ui_kit::hit(pin.x - pad, bar + pin.y - pad, pin.x + pin.w + pad,
                            bar + pin.y + pin.h + pad,
                            [frag = pin.fragment, y = bar + pin.y] { open_note(frag, y); });
        }
    }

    if(selecting()) {
        draw_selection(layer);
        if(g_sel.menu) {
            // 菜单开着时点正文是「算了」而不是翻页:先铺一层接住所有点击,再把
            // 按钮画上去 —— 命中表从后往前扫,按钮排在后面,自己那两块还是按钮赢。
            ui_kit::hit(0, panel_top(), screen_w(), panel_bottom(), [] { clear_selection(); });
            draw_select_menu(layer);
        }
    }

    if(g_mark.open) {
        // 同上:菜单开着的时候点正文是「算了」。
        ui_kit::hit(0, panel_top(), screen_w(), panel_bottom(), [] { close_mark_menu(); });
        draw_mark_menu(layer);
    }

    if(g_note.open) {
        // 点卡片外面 = 关掉。先铺这一层,再画卡片 —— 卡片自己的命中区排在后面,自己赢。
        ui_kit::hit(0, panel_top(), screen_w(), panel_bottom(), [] { close_note(); });
        draw_note_card(layer);
    }

    if(g_mode == Mode::None) return;

    const int visible = ui_list::visible_rows(panel_top(), panel_bottom());
    g_model.clamp(visible);
    switch(g_mode) {
    case Mode::Menu:
        ui_list::draw(layer, g_model, panel_top(), panel_bottom(),
                      [](int index) { choose_menu(index); });
        break;
    case Mode::Toc:
        ui_list::draw(layer, g_model, panel_top(), panel_bottom(),
                      [](int index) { choose_toc(index); });
        break;
    case Mode::Bookmarks:
        ui_list::draw(layer, g_model, panel_top(), panel_bottom(),
                      [](int index) { choose_bookmark(index); });
        break;
    case Mode::Annotate:
        ui_list::draw(layer, g_model, panel_top(), panel_bottom(),
                      [](int index) { choose_annotation(index); });
        break;
    default:
        break;
    }
}

bool key(int key) {
    if(ui_settings::overlay_open()) return ui_settings::key(key);

    // 注文卡片最优先:它开着的时候那几个键是「关/滚」,不是翻页。
    if(note_key(key)) return true;

    // 点中已有划线弹的那一条,和选字同一优先级 —— 都在正文之上。
    if(mark_key(key)) return true;

    // 选字优先于一切:这时候方向键是挪光标、扩选,不是翻页。
    if(select_key(key)) return true;

    const int visible = ui_list::visible_rows(panel_top(), panel_bottom());

    if(g_mode != Mode::None) {
        if(key == 27) {
            close_to_menu();  // 从目录/书签退回菜单,从菜单退回正文
            return true;
        }
        // 「进度」那一行:左右键跳章。翻页键在这儿没用(页码要重排才对得上),
        // 但一章内跳章是立刻生效的。
        if(g_mode == Mode::Menu && (key == KEY_LEFT || key == KEY_RIGHT)) {
            if(g_model.sel == kMenuProgress) {
                const int target = reader_page::chapter_index() + (key == KEY_RIGHT ? 1 : -1);
                if(!reader_page::goto_chapter(target)) ui_notice("到头了");
                build_menu();
                app_invalidate();
                return true;
            }
            return false;
        }
        if(g_mode == Mode::Bookmarks && (key == 'd' || key == 'D' || key == 127)) {
            const int index = g_model.sel;
            if(index >= 0 && index < (int)g_bookmark_indices.size() &&
               g_bookmark_indices[index] >= 0) {
                shelf::remove_bookmark(reader_page::path(), g_bookmark_indices[index]);
                build_bookmarks();
                app_invalidate();
            }
            return true;
        }
        if(g_mode == Mode::Annotate && (key == 'd' || key == 'D' || key == 127)) {
            const int index = g_model.sel;
            if(index >= 0 && index < (int)g_annot_indices.size() &&
               g_annot_indices[index] >= 0) {
                annotations::remove(reader_page::path(), g_annot_indices[index]);
                // 划线是烤进 canvas 的:删掉之后当前页还得重画一遍才看得出少了一条。
                reader_page::invalidate();
                ui_notice("已删掉这条划线");
                build_annotations();
                app_invalidate();
            }
            return true;
        }

        const int chosen = ui_list::key(g_model, key, visible);
        if(chosen == -2) return false;
        // Esc 上面已经处理过,走到这儿只可能是回车。
        if(chosen < 0) return true;
        switch(g_mode) {
        case Mode::Menu: choose_menu(chosen); break;
        case Mode::Toc: choose_toc(chosen); break;
        case Mode::Annotate: choose_annotation(chosen); break;
        default: choose_bookmark(chosen); break;
        }
        return true;
    }

    switch(key) {
    case KEY_LEFT:
    case KEY_PAGE_UP:
    case 8:  // Backspace
        reader_page::prev_page();
        return true;
    case KEY_RIGHT:
    case KEY_PAGE_DOWN:
    case ' ':  // 空格。拇指区那几颗键都够得着,翻页不用非去够方向键。
        reader_page::next_page();
        return true;
    case KEY_HOME:
        reader_page::goto_beginning();
        return true;
    case KEY_END:
        reader_page::goto_end();
        return true;
    case 'h':
    case 'H':
        start_keyboard_selection();
        return true;
    case '\n':
    case '\r':
    case 'm':
    case 'M':
    case KEY_LSHIFT_TAP:
        open_mode(Mode::Menu);
        return true;
    default:
        return false;
    }
}

bool long_press(int x, int y) {
    // 浮层开着时手底下是菜单,长按不该穿透到正文去。已经有划线菜单弹着的时候也是
    // —— 那一按是想在菜单外面的正文上重新起一个选区,不是选中底下那条划线。
    // 注文卡片开着的时候同理:长按该算在卡片上,不该在底下起选区。
    if(g_mode != Mode::None || ui_settings::overlay_open() || g_mark.open || g_note.open)
        return false;
    const int bar = reader_page::bar_height();
    if(y < bar) return false;  // 状态栏那一条不算正文
    const int at = reader_page::char_at(x, y - bar);
    // 这一页的几何还没算出来(刚翻页、这一帧还没重画)——这一下不收,当点按算。
    if(at < 0) return false;
    g_sel = Selection{};
    g_sel.active = true;
    g_sel.chapter = reader_page::chapter_index();
    g_sel.anchor = at;
    g_sel.focus = at;
    refresh_bounds();
    app_invalidate();
    return true;
}

// 注文卡片开着的时候,上下拖动是滚注文(校注长的书要这个)。收下了返回 true。
bool drag(int dy) {
    if(!g_note.open) return false;
    g_note.scroll -= dy;
    app_invalidate();
    return true;
}

void select_move(int x, int y) {
    if(!g_sel.active) return;
    // 手指挪出正文也照收:char_at 会给回页面里最近的那个字,也就是夹在边上。
    // 跨页扩选没做 —— 下一页的几何还没排出来,硬要跨就得先翻页重排,不值当。
    const int at = reader_page::char_at(x, y - reader_page::bar_height());
    if(at < 0) return;
    g_sel.focus = at;
    refresh_bounds();
    app_invalidate();
}

void select_end() {
    if(!g_sel.active) return;
    g_sel.active = false;
    // 手指没挪过就只选中了一个字,照样出菜单:长按本来就按足了半秒,弹出来才是
    // 「这一下有着落」的反馈,不弹反而像没反应。
    g_sel.menu = true;
    g_sel.action = kSelectHighlight;
    app_invalidate();
}

}  // namespace ui_reader
