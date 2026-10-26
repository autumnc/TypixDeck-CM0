#include "ui_shelf.h"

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
#include "ui_list.h"
#include "util.h"

#include <algorithm>
#include <string>
#include <vector>

namespace ui_shelf {

namespace {

struct Row {
    std::string label;
    std::string value;
    std::string path;
    bool is_dir = false;
    // 从最近在读点进来的行带着上次的位置,书库列表里点进来的从头开始。
    bool recent = false;
    int chapter = 0;
    int char_offset = 0;
    // 「..」那一行。它的 path 是父目录,管理动作落到它头上能把当前目录本身删掉。
    bool up = false;
};

// 这一屏的四种样子。列表是常态;后三种都是对着某一行做事,目标整行拷在 g_target
// 里 —— 菜单开着的时候列表不会重扫,拷一份就不用惦记下标还对不对得上。
enum class Mode { List, Menu, Confirm, Info };
enum MenuRow { kMenuOpen = 0, kMenuRename, kMenuDelete, kMenuInfo };

std::string g_dir;
std::vector<Row> g_rows;
ui_list::Model g_model;
bool g_loaded = false;

Mode g_mode = Mode::List;
ui_list::Model g_menu_model;
Row g_target;
int g_target_index = -1;
bool g_confirm_yes = false;

// 路径栏的高度。ui_list 的面板从它下面开始。
int pathbar_h() { return ui_line_h() + ui_px(16); }

// ~/Books/子目录 → ~/Books/子目录,家目录换成 ~ 省掉一长串。
std::string pretty_dir(const std::string &dir) {
    const std::string home = home_dir();
    if(dir == home) return "~";
    if(dir.size() > home.size() && dir.compare(0, home.size(), home) == 0 && dir[home.size()] == '/')
        return "~" + dir.substr(home.size());
    return dir;
}

void add_row(Row row) {
    ui_list::Row r;
    r.label = row.label;
    r.value = row.value;
    r.enabled = row.is_dir || row.recent || !row.path.empty();
    g_rows.push_back(std::move(row));
    g_model.rows.push_back(std::move(r));
}

void reload_rows() {
    g_rows.clear();
    g_model.rows.clear();
    g_model.sel = 0;
    g_model.scroll = 0;

    const std::string root = path_normalize(g_settings.library_dir());
    const bool at_root = path_normalize(g_dir) == root;

    // 最近在读只在书库根目录显示 —— 进了子目录还顶着别人的进度会让人以为看错了。
    if(at_root) {
        const std::vector<shelf::Recent> recents = shelf::recents();
        if(!recents.empty()) {
            add_row({"最近在读", "", "", false, false, 0, 0});
            for(const shelf::Recent &r : recents) {
                Row row;
                row.label = r.title;
                row.value = "第 " + std::to_string(r.chapter + 1) + " 章";
                row.path = r.path;
                row.recent = true;
                row.chapter = r.chapter;
                row.char_offset = r.char_offset;
                add_row(std::move(row));
            }
        }
    }

    if(!at_root) {
        Row up;
        up.label = "..";
        up.path = path_dirname(g_dir);
        up.is_dir = true;
        up.up = true;
        add_row(std::move(up));
    }

    const std::vector<shelf::Entry> entries = shelf::list(g_dir);
    if(!entries.empty() && at_root && !g_rows.empty()) {
        add_row({"全部文件", "", "", false, false, 0, 0});
    }
    for(const shelf::Entry &e : entries) {
        Row row;
        row.path = e.path;
        row.is_dir = e.is_dir;
        if(e.is_dir) {
            row.label = e.name + "/";
        } else {
            // 书名不带扩展名更清爽,epub 和 txt 打开方式也一样,没必要区分。
            row.label = e.name;
            const std::string ext = path_ext(e.name);
            if(!ext.empty()) row.label.resize(row.label.size() - ext.size());
            row.value = format_size(e.size);
        }
        add_row(std::move(row));
    }

    g_loaded = true;
}

// 打开 g_target 指着的那一行。回车和菜单里的「打开」都走这里 —— 两处本来就该
// 是一回事。
void open_target() {
    if(g_target.is_dir) {
        if(!dir_exists(g_target.path)) {
            ui_notice("这个目录不在了");
            return;
        }
        g_dir = g_target.path;
        reload_rows();
        app_invalidate();
        return;
    }
    ui_open_reader(g_target.path, g_target.recent ? g_target.chapter : 0,
                   g_target.recent ? g_target.char_offset : 0);
}

void open_row(int index) {
    if(index < 0 || index >= (int)g_rows.size()) return;
    g_target = g_rows[index];
    g_target_index = index;
    open_target();
}

// ------------------------------------------------------------------ 管理

// 书没了要收尾的地方不止一处,集中放这里:关掉阅读页(正开着的是这本的话)、
// 删文件、把列表重扫一遍。光标停回原来那一格 —— 删掉之后那一格已经是下一本了。
void delete_target() {
    const std::string path = g_target.path;
    const int index = g_target_index;
    std::string label = g_target.label;
    if(!label.empty() && label.back() == '/') label.pop_back();

    g_mode = Mode::List;
    ui_close_book(path);
    const shelf::RemoveResult result = shelf::remove_entry(path);
    if(result == shelf::RemoveResult::NotEmpty)
        ui_notice("「" + label + "」里还有东西,先清空再删");
    else if(result == shelf::RemoveResult::Failed)
        ui_notice("删不掉「" + label + "」");
    else
        ui_notice("已删除「" + label + "」");

    reload_rows();
    if(index >= 0 && index < (int)g_rows.size()) g_model.sel = index;
    app_invalidate();
}

void build_menu_model() {
    g_menu_model.rows.clear();
    g_menu_model.title = g_target.label;
    g_menu_model.rows.push_back({"打开", "", true});
    g_menu_model.rows.push_back({"重命名", "", true});
    // 「只能删空的」写在这一行上,省得选中了才知道删不动。
    g_menu_model.rows.push_back({"删除", g_target.is_dir ? "目录只能删空的" : "", true});
    g_menu_model.rows.push_back({"查看信息", "", true});
    g_menu_model.sel = 0;
    g_menu_model.scroll = 0;
}

// 书在列表上显示的是不带扩展名的书名,编辑器里也照那个带出来。但存回去的时候得把
// 原来那个扩展名接上 —— 不然改完名它就不是「书」了(shelf::is_book 只认 epub/txt),
// 会直接从书架上消失。
std::string full_name_after_rename(const std::string &typed) {
    if(g_target.is_dir) return typed;
    const std::string ext = path_ext(g_target.path);
    // 后缀他自己打上了就不再接一遍。
    if(ext.empty() || path_ext(typed) == ext) return typed;
    return typed + ext;
}

// 带进编辑器里的初始名字。目录行在列表上带着个「/」,那是画给人看的,不能带进
// 编辑器 —— 带进去回车就等于往名字里塞了个斜杠。
std::string editable_name() {
    const std::string name = path_basename(g_target.path);
    if(g_target.is_dir) return name;
    const std::string ext = path_ext(name);
    return ext.empty() ? name : name.substr(0, name.size() - ext.size());
}

void do_rename(const std::string &name) {
    const std::string old_path = g_target.path;
    const std::string typed = full_name_after_rename(name);
    g_mode = Mode::List;

    if(typed.empty()) return;
    if(path_basename(old_path) == typed) return;  // 没改

    // 正读着的书要是就在被改名的这一支底下(改名的是目录时),先把它关上 —— 它的
    // 路径跟着变了,留着一个指向不存在文件的阅读状态没意义。
    if(reader_page::is_open()) {
        const std::string open = path_normalize(reader_page::path());
        const std::string old_norm = path_normalize(old_path);
        const bool inside = g_target.is_dir && open.size() > old_norm.size() &&
                            open.compare(0, old_norm.size(), old_norm) == 0 &&
                            open[old_norm.size()] == '/';
        if(open == old_norm || inside) ui_close_book(reader_page::path());
    }

    const std::string new_path = path_join(path_dirname(old_path), typed);
    switch(shelf::rename_entry(old_path, typed)) {
    case shelf::RenameResult::Ok:
        ui_notice("已改名为「" + typed + "」");
        break;
    case shelf::RenameResult::Exists:
        ui_notice("「" + typed + "」已经有了");
        break;
    case shelf::RenameResult::InvalidName:
        ui_notice("这个名字不能用");
        break;
    case shelf::RenameResult::Missing:
        ui_notice("这一项已经不在了");
        break;
    default:
        ui_notice("改不了名字");
        break;
    }

    reload_rows();
    // 光标跟到改名之后那一行上 —— 列表是按名字排的,它多半换位置了。
    for(size_t i = 0; i < g_rows.size(); ++i) {
        if(path_normalize(g_rows[i].path) == path_normalize(new_path)) {
            g_model.sel = (int)i;
            break;
        }
    }
    app_invalidate();
}

// 改名复用底部那条内联编辑器(和划线笔记同一套,中文由它带的输入法管)。
void open_rename() {
    g_mode = Mode::List;
    app_invalidate();
    ui_edit::open(g_target.is_dir ? "改目录名" : "改书名", editable_name(),
                  [](bool ok, const std::string &text) {
                      if(ok) do_rename(text);
                      else app_invalidate();
                  });
}

void choose_menu(int index) {
    switch(index) {
    case kMenuOpen:
        g_mode = Mode::List;
        open_target();
        break;
    case kMenuRename:
        open_rename();
        break;
    case kMenuDelete:
        // 默认落在「取消」上:删除收不回来,不该一进来回车就没了。
        g_confirm_yes = false;
        g_mode = Mode::Confirm;
        break;
    case kMenuInfo: g_mode = Mode::Info; break;
    default: return;
    }
    app_invalidate();
}

// 在光标那一行上开管理菜单。「..」不参与 —— 它的 path 是父目录,删除落到它头上
// 等于把当前目录端掉。
void open_menu() {
    if(g_model.sel < 0 || g_model.sel >= (int)g_rows.size()) return;
    g_target = g_rows[g_model.sel];
    g_target_index = g_model.sel;
    if(g_target.up) return;
    build_menu_model();
    g_mode = Mode::Menu;
    app_invalidate();
}

struct InfoRow {
    std::string key;
    std::string value;
};

std::vector<InfoRow> build_info() {
    std::vector<InfoRow> out;
    const std::string &path = g_target.path;
    out.push_back({"位置", pretty_dir(path)});
    if(g_target.is_dir) {
        // list() 把子目录也算一条,分开数才说得准。
        int books = 0, dirs = 0;
        for(const shelf::Entry &e : shelf::list(path))
            if(e.is_dir) ++dirs;
            else ++books;
        std::string inside = std::to_string(books) + " 本书";
        if(dirs > 0) inside += " · " + std::to_string(dirs) + " 个子目录";
        out.push_back({"里面", inside});
    } else {
        out.push_back({"大小", format_size(file_size(path))});
        out.push_back({"格式", path_ext(path) == ".txt" ? "TXT" : "EPUB"});
        out.push_back({"书签", std::to_string(shelf::bookmarks(path).size()) + " 个"});
        // 最近在读那一行从最近列表里找同名的那条 —— 书库列表里点进来的行自己不带
        // 进度,这里才是唯一能拿到的地方。查不到就是还没读过。
        std::string progress = "还没读过";
        for(const shelf::Recent &r : shelf::recents()) {
            if(r.path != path) continue;
            progress = "第 " + std::to_string(r.chapter + 1) + " 章";
            const std::string when = format_time_ms(r.opened * 1000);
            if(!when.empty()) progress += " · " + when;
            break;
        }
        out.push_back({"最近在读", progress});
    }
    const int64_t mtime = file_mtime(path);
    if(mtime > 0) out.push_back({"修改时间", format_time_ms(mtime * 1000)});
    return out;
}

void draw_menu(lv_obj_t *layer) {
    const int visible = ui_list::visible_rows(ui_home_top(), ui_home_bottom());
    g_menu_model.clamp(visible);
    ui_list::draw(layer, g_menu_model, ui_home_top(), ui_home_bottom(), [](int index) {
        choose_menu(index);
    });
}

// 删除单独问一遍。列表不画,只留中间这个框 —— 那句话盖在一屏书名上面,会让人
// 分不清哪一屏在等回答。
void draw_confirm(lv_obj_t *layer) {
    const int pad = ui_px(24);
    const int w = ui_px(560);
    const int btn_h = ui_line_h() + ui_px(16);
    const int h = pad * 2 + ui_line_h() * 2 + ui_px(20) + btn_h;
    const int x = (lv_display_get_horizontal_resolution(nullptr) - w) / 2;
    const int y = (ui_home_top() + ui_home_bottom() - h) / 2;

    lv_obj_t *frame = ui_kit::box(layer, x, y, w, h, g_theme.bg);
    lv_obj_set_style_border_width(frame, 2, 0);
    lv_obj_set_style_border_color(frame, g_theme.fg, 0);
    lv_obj_set_style_radius(frame, ui_px(10), 0);

    lv_obj_t *q = ui_kit::label(layer, "删除「" + g_target.label + "」?", g_theme.fg);
    lv_obj_set_pos(q, x + pad, y + pad);
    lv_obj_set_width(q, w - pad * 2);
    lv_obj_set_height(q, ui_line_h());  // 高度不钉住,LONG_DOT 会折行而不是截断
    lv_label_set_long_mode(q, LV_LABEL_LONG_DOT);

    lv_obj_t *hint = ui_kit::label(
        layer, g_target.is_dir ? "这个目录会被删掉。" : "这个文件会被删掉,收不回来。",
        g_theme.muted);
    lv_obj_set_pos(hint, x + pad, y + pad + ui_line_h() + ui_px(6));

    const int by = y + h - pad - btn_h;
    const int bw = (w - pad * 2 - ui_px(20)) / 2;
    struct Btn {
        const char *text;
        bool yes;
    };
    const Btn btns[] = {{"取消", false}, {"删除", true}};
    for(int i = 0; i < 2; ++i) {
        const int bx = x + pad + i * (bw + ui_px(20));
        const bool sel = btns[i].yes == g_confirm_yes;
        if(sel) ui_kit::box(layer, bx, by, bw, btn_h, g_theme.fg);
        lv_obj_t *text = ui_kit::label(layer, btns[i].text, sel ? g_theme.bg : g_theme.fg);
        lv_obj_set_pos(text, bx, by + ui_px(8));
        lv_obj_set_width(text, bw);
        lv_obj_set_style_text_align(text, LV_TEXT_ALIGN_CENTER, 0);
        const bool yes = btns[i].yes;
        ui_kit::hit(bx, by, bx + bw, by + btn_h, [yes] {
            if(yes) {
                delete_target();
                return;
            }
            g_confirm_yes = false;
            g_mode = Mode::List;
            app_invalidate();
        });
    }
}

// 一本书的信息就这么几行,一次全画出来,不滚动 —— 路径可能很长,让它按字折行,
// 竖着排的实际高度得量一次才知道,所以每行都要 update_layout。
void draw_info(lv_obj_t *layer) {
    const int pad = ui_px(24);
    const int w = lv_display_get_horizontal_resolution(nullptr);
    const int bottom = ui_home_bottom();
    int y = ui_home_top();

    lv_obj_t *title = ui_kit::label(layer, g_target.label, g_theme.heading);
    lv_obj_set_pos(title, pad, y);
    lv_obj_set_width(title, w - pad * 2);
    lv_label_set_long_mode(title, LV_LABEL_LONG_WRAP);
    lv_obj_update_layout(title);
    y += lv_obj_get_height(title) + ui_px(12);
    ui_kit::box(layer, pad, y, w - pad * 2, 1, g_theme.muted);
    y += ui_px(14);

    const int key_w = ui_px(160);
    for(const InfoRow &row : build_info()) {
        lv_obj_t *k = ui_kit::label(layer, row.key, g_theme.muted);
        lv_obj_set_pos(k, pad, y);
        lv_obj_set_width(k, key_w);
        lv_obj_set_height(k, ui_line_h());  // 高度不钉住,LONG_DOT 会折行而不是截断
        lv_label_set_long_mode(k, LV_LABEL_LONG_DOT);

        lv_obj_t *v = ui_kit::label(layer, row.value, g_theme.fg);
        lv_obj_set_pos(v, pad + key_w, y);
        lv_obj_set_width(v, w - pad * 2 - key_w);
        lv_label_set_long_mode(v, LV_LABEL_LONG_WRAP);
        lv_obj_update_layout(v);
        const int line = ui_line_h();
        y += (lv_obj_get_height(v) > line ? lv_obj_get_height(v) : line) + ui_px(10);
        if(y > bottom) break;
    }

    lv_obj_t *hint = ui_kit::label(layer, "Esc 返回", g_theme.muted);
    lv_obj_set_pos(hint, pad, bottom - ui_line_h());
}

}  // namespace

void reload() {
    // 重扫 = 一切归位。菜单/确认框都是对着列表里某一行开的,列表要重来,那些也不
    // 该留着(切走再切回来还停在一个删了一半的确认框上最吓人)。
    g_mode = Mode::List;
    const std::string root = g_settings.library_dir();
    if(g_dir.empty() || !dir_exists(g_dir) || !dir_exists(root)) g_dir = root;
    // 书库目录被改过(或者原来的目录没了)就把人领回根目录,别停在一个死路径上。
    const std::string norm = path_normalize(g_dir);
    const std::string norm_root = path_normalize(root);
    if(norm != norm_root && norm.compare(0, norm_root.size(), norm_root) != 0) g_dir = root;
    reload_rows();
}

void reset_to_root() {
    g_dir = g_settings.library_dir();
    g_loaded = false;
    reload();
}

void draw(lv_obj_t *layer) {
    if(!g_loaded) reload();

    switch(g_mode) {
    case Mode::Menu:
        draw_menu(layer);
        return;
    case Mode::Confirm:
        draw_confirm(layer);
        return;
    case Mode::Info:
        draw_info(layer);
        return;
    case Mode::List: break;
    }

    const int top = ui_home_top();
    const int bottom = ui_home_bottom();
    const int list_top = top + pathbar_h();

    lv_obj_t *path = ui_kit::label(layer, pretty_dir(g_dir), g_theme.muted);
    lv_obj_set_pos(path, ui_px(20), top + ui_px(8));
    lv_obj_set_width(path, lv_display_get_horizontal_resolution(nullptr) - ui_px(40));
    lv_obj_set_height(path, ui_line_h());  // 高度不钉住,LONG_DOT 会折行而不是截断
    lv_label_set_long_mode(path, LV_LABEL_LONG_DOT);
    // 点路径栏 = 上一级。触屏上没有 Backspace,这是唯一的退路。
    if(path_normalize(g_dir) != path_normalize(g_settings.library_dir())) {
        ui_kit::hit(0, top, lv_display_get_horizontal_resolution(nullptr), list_top, [] {
            g_dir = path_dirname(g_dir);
            reload_rows();
            app_invalidate();
        });
    }
    ui_kit::box(layer, 0, list_top - ui_px(6), lv_display_get_horizontal_resolution(nullptr), 1,
                g_theme.muted);

    if(g_rows.empty()) {
        lv_obj_t *hint = ui_kit::label(layer, "这个目录里没有书。\n把 epub 或 txt 拷进 "
                                             "~/Books 就会出现在这里。",
                                       g_theme.muted);
        lv_obj_set_pos(hint, ui_px(20), list_top + ui_px(20));
        lv_obj_set_width(hint, lv_display_get_horizontal_resolution(nullptr) - ui_px(40));
        lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
        return;
    }

    const int visible = ui_list::visible_rows(list_top, bottom);
    g_model.clamp(visible);
    ui_list::draw(layer, g_model, list_top, bottom, [](int index) {
        open_row(index);
        app_invalidate();
    });
}

bool key(int key) {
    // 后三种样子都是模态的:它们开着的时候什么键都不该漏到下面去,不然左右键会把
    // tab 切走、菜单却还留在原地。
    if(g_mode == Mode::Info) {
        switch(key) {
        case 27:
        case 'q':
        case 'Q':
        case 8:
        case 127:
        case '\n':
        case '\r':
        case KEY_LSHIFT_TAP:
        case 'm':
        case 'M':
            g_mode = Mode::List;
            app_invalidate();
            break;
        default: break;
        }
        return true;
    }

    if(g_mode == Mode::Confirm) {
        switch(key) {
        case KEY_LEFT:
        case KEY_RIGHT:
        case '\t': g_confirm_yes = !g_confirm_yes; break;
        case '\n':
        case '\r':
        case KEY_LSHIFT_TAP:
            if(g_confirm_yes) delete_target();
            else g_mode = Mode::List;
            break;
        case 27:
        case 'q':
        case 'Q':
        case 8:
        case 127: g_mode = Mode::List; break;
        default: break;
        }
        app_invalidate();
        return true;
    }

    if(g_mode == Mode::Menu) {
        if(key == 27 || key == 'q' || key == 'Q' || key == 'm' || key == 'M') {
            g_mode = Mode::List;
            app_invalidate();
            return true;
        }
        const int visible = ui_list::visible_rows(ui_home_top(), ui_home_bottom());
        const int chosen = ui_list::key(g_menu_model, key, visible);
        if(chosen < 0) return true;
        choose_menu(chosen);
        return true;
    }

    const int top = ui_home_top();
    const int list_top = top + pathbar_h();
    const int visible = ui_list::visible_rows(list_top, ui_home_bottom());
    if(g_rows.empty()) return false;

    if(key == 'm' || key == 'M') {
        open_menu();
        return true;
    }
    if(key == 8 || key == 127) {  // Backspace / Delete
        const std::string root = path_normalize(g_settings.library_dir());
        if(path_normalize(g_dir) != root) {
            g_dir = path_dirname(g_dir);
            reload_rows();
            app_invalidate();
        }
        return true;
    }
    const int chosen = ui_list::key(g_model, key, visible);
    if(chosen == -2) return false;
    if(chosen < 0) return false;  // Esc 不在这里处理,交给上层
    open_row(chosen);
    return true;
}

}  // namespace ui_shelf
