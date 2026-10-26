#include "ui_list.h"

#include "key_codes.h"
#include "theme.h"
#include "ui.h"
#include "ui_kit.h"

#include <algorithm>

namespace ui_list {

namespace {

int screen_w() { return lv_display_get_horizontal_resolution(nullptr); }

int header_h() { return ui_line_h() + ui_px(20); }

int first_enabled(const Model &m) {
    for(size_t i = 0; i < m.rows.size(); ++i)
        if(m.rows[i].enabled) return (int)i;
    return -1;
}

// 从 from 出发朝 dir 找下一个可选行。找不到保持原地。
int step(const Model &m, int from, int dir) {
    const int n = (int)m.rows.size();
    for(int i = from + dir; i >= 0 && i < n; i += dir)
        if(m.rows[i].enabled) return i;
    return from;
}

}  // namespace

bool Model::usable() const { return first_enabled(*this) >= 0; }

void Model::clamp(int visible) {
    const int first = first_enabled(*this);
    if(first < 0) {
        sel = 0;
        scroll = 0;
        return;
    }
    if(sel < 0 || sel >= (int)rows.size() || !rows[sel].enabled) sel = first;
    if(visible < 1) visible = 1;
    if(scroll > sel) scroll = sel;
    if(sel >= scroll + visible) scroll = sel - visible + 1;
    if(scroll > (int)rows.size() - visible) scroll = std::max(0, (int)rows.size() - visible);
    if(scroll < 0) scroll = 0;
}

int row_height() { return ui_line_h() + ui_px(18); }

int visible_rows(int top, int bottom) {
    const int h = bottom - top - header_h();
    if(h <= 0) return 0;
    const int n = h / row_height();
    return n > 0 ? n : 0;
}

void draw(lv_obj_t *parent, const Model &m, int top, int bottom,
          std::function<void(int)> on_tap) {
    if(!m.usable() || bottom <= top) return;
    const int w = screen_w();
    const int pad = ui_px(20);

    // 面板底色压住底下的正文 —— 阅读页的 canvas 一直挂在那儿,不铺一层会串味。
    ui_kit::box(parent, 0, top, w, bottom - top, g_theme.bg);
    ui_kit::box(parent, 0, top, w, 1, g_theme.muted);

    lv_obj_t *title = ui_kit::label(parent, m.title, g_theme.heading);
    lv_obj_set_pos(title, pad, top + ui_px(10));

    const int rh = row_height();
    const int visible = visible_rows(top, bottom);
    const int rows_y = top + header_h();
    for(int i = 0; i < visible; ++i) {
        const int idx = m.scroll + i;
        if(idx >= (int)m.rows.size()) break;
        const Row &row = m.rows[idx];
        const int y = rows_y + rh * i;
        const bool sel = idx == m.sel;
        if(sel) ui_kit::box(parent, 0, y, w, rh, g_theme.fg);

        const lv_color_t fg = !row.enabled ? g_theme.muted : (sel ? g_theme.bg : g_theme.fg);
        lv_obj_t *text = ui_kit::label(parent, row.label, fg);
        lv_obj_set_pos(text, pad, y + ui_px(9));
        lv_obj_set_width(text, w - pad * 2 - ui_px(160));
        lv_obj_set_height(text, ui_line_h());  // 高度不钉住,LONG_DOT 会折行而不是截断
        lv_label_set_long_mode(text, LV_LABEL_LONG_DOT);

        if(!row.value.empty()) {
            lv_obj_t *value = ui_kit::label(parent, row.value, g_theme.muted);
            lv_obj_align(value, LV_ALIGN_TOP_RIGHT, -pad, y + ui_px(9));
        }
        if(row.enabled && on_tap) {
            const int chosen = idx;
            ui_kit::hit(0, y, w, y + rh, [on_tap, chosen] { on_tap(chosen); });
        }
    }

    // 滚动条。行数不超出可见区就不画。
    const int total = (int)m.rows.size();
    if(total > visible && visible > 0) {
        const int track = bottom - rows_y;
        const int bar_h = std::max(ui_px(24), track * visible / total);
        const int bar_y = rows_y + (track - bar_h) * m.scroll / std::max(1, total - visible);
        ui_kit::box(parent, w - ui_px(5), bar_y, ui_px(3), bar_h, g_theme.muted);
    }
}

int key(Model &m, int k, int visible) {
    switch(k) {
    case KEY_UP:
        m.sel = step(m, m.sel, -1);
        break;
    case KEY_DOWN:
        m.sel = step(m, m.sel, +1);
        break;
    case KEY_PAGE_UP:
        for(int i = 0; i < visible; ++i) m.sel = step(m, m.sel, -1);
        break;
    case KEY_PAGE_DOWN:
        for(int i = 0; i < visible; ++i) m.sel = step(m, m.sel, +1);
        break;
    case KEY_HOME: {
        const int first = first_enabled(m);
        if(first >= 0) m.sel = first;
        break;
    }
    case KEY_END: {
        for(size_t i = m.rows.size(); i-- > 0;) {
            if(m.rows[i].enabled) {
                m.sel = (int)i;
                break;
            }
        }
        break;
    }
    case '\n':
    case '\r':
    case KEY_LSHIFT_TAP:
        return m.sel;
    case 27:
    case 'q':
    case 'Q':
        return -1;
    default:
        return -2;
    }
    m.clamp(visible);
    return -2;
}

}  // namespace ui_list
