#include "ime_bar.h"

#include "typix_ime.h"

#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr int kPad = 4;        // 框内边距
constexpr int kRuleGap = 2;    // 分隔线上下各留的空隙
constexpr int kRuleH = 1;
constexpr int kCandPerPage = 5;

lv_font_t *g_font = nullptr;
lv_obj_t *g_root = nullptr;    // 候选条挂在哪块屏幕上
lv_obj_t *g_bar = nullptr;     // 框本体
lv_obj_t *g_head = nullptr;    // 编码行
lv_obj_t *g_rule = nullptr;    // 分隔线
lv_obj_t *g_cands = nullptr;   // 候选行

const lv_font_t *font() {
    return g_font ? g_font : LV_FONT_DEFAULT;
}

int line_h() {
    const int lh = lv_font_get_line_height(font());
    return lh < 12 ? 12 : lh;
}

int bar_h() {
    return kPad * 2 + line_h() + kRuleGap * 2 + kRuleH + line_h();
}

int measure(const char *text) {
    if(!text) return 0;
    return int(lv_text_get_width(text, (uint32_t)std::strlen(text), font(), 0));
}

void build(lv_obj_t *root) {
    g_root = root;
    g_bar = lv_obj_create(root);
    lv_obj_remove_style_all(g_bar);
    lv_obj_set_style_bg_color(g_bar, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(g_bar, LV_OPA_90, 0);
    lv_obj_set_style_border_width(g_bar, 1, 0);
    lv_obj_set_style_border_color(g_bar, lv_color_white(), 0);
    lv_obj_set_style_radius(g_bar, 6, 0);
    lv_obj_set_style_pad_all(g_bar, kPad, 0);
    lv_obj_remove_flag(g_bar, LV_OBJ_FLAG_SCROLLABLE);

    g_head = lv_label_create(g_bar);
    g_cands = lv_label_create(g_bar);
    for(lv_obj_t *l : {g_head, g_cands}) {
        lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_color(l, lv_color_white(), 0);
        lv_obj_set_style_text_font(l, font(), 0);
        lv_obj_set_style_text_letter_space(l, 0, 0);
        lv_obj_set_style_text_line_space(l, 0, 0);
        lv_obj_set_style_pad_all(l, 0, 0);
        lv_obj_remove_flag(l, LV_OBJ_FLAG_SCROLLABLE);
    }
    g_rule = lv_obj_create(g_bar);
    lv_obj_remove_style_all(g_rule);
    lv_obj_set_style_bg_color(g_rule, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(g_rule, LV_OPA_COVER, 0);
    lv_obj_remove_flag(g_rule, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(g_bar, LV_OBJ_FLAG_HIDDEN);
}

void destroy() {
    g_bar = g_head = g_rule = g_cands = nullptr;
    g_root = nullptr;
}

// 候选条贴在搜索框上/下沿。搜索框位置固定,不用像 GTD 那样跟着光标跑。
void place(lv_obj_t *ta, int bar_w, int bar_height, int screen_w, int screen_h) {
    lv_area_t a{};
    lv_obj_get_coords(ta, &a);
    int x = a.x1;
    int y = a.y2 + 6;
    if(y + bar_height > screen_h - 8) y = a.y1 - 6 - bar_height;
    if(y < 8) y = 8;
    if(x + bar_w > screen_w - 8) x = screen_w - 8 - bar_w;
    if(x < 8) x = 8;
    lv_obj_set_pos(g_bar, x, y);
    lv_obj_set_size(g_bar, bar_w, bar_height);
}

}  // namespace

void ime_bar_set_font(lv_font_t *font_) {
    g_font = font_;
    typix_ime().set_width_fn(measure);
}

void ime_bar_reset() { destroy(); }

void ime_bar_refresh(lv_obj_t *ta) {
    if(!ta) {
        if(g_bar) lv_obj_add_flag(g_bar, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_t *root = lv_obj_get_screen(ta);
    if(!root) return;
    if(root != g_root || !g_bar || lv_obj_get_parent(g_bar) != root) {
        destroy();
        build(root);
    }

    TypixIme &ime = typix_ime();
    if(!ime.active() || !ime.composing()) {
        lv_obj_add_flag(g_bar, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_remove_flag(g_bar, LV_OBJ_FLAG_HIDDEN);

    ime.set_display_width(0);   // 0 = 让后端把整页候选都交出来
    ime.set_page_size(kCandPerPage);

    const std::string head = ime.composition();
    const auto &cands = ime.candidates();
    const int hi = ime.highlight_index();
    std::string text;
    for(size_t i = 0; i < cands.size(); ++i) {
        std::string part = std::to_string(int(i) + 1) + "." + cands[i];
        if(int(i) == hi) part = "[" + part + "]";
        if(!text.empty()) text += ' ';
        text += part;
    }

    const int head_w = measure(head.c_str());
    const int cand_w = measure(text.c_str());
    int box_w = (head_w > cand_w ? head_w : cand_w) + kPad * 2 + 2;
    if(box_w < 160) box_w = 160;
    const int screen_w = lv_obj_get_width(lv_screen_active());
    const int screen_h = lv_obj_get_height(lv_screen_active());
    if(box_w > screen_w - 16) box_w = screen_w - 16;

    lv_label_set_text(g_head, head.c_str());
    lv_label_set_text(g_cands, text.c_str());
    const int content_w = box_w - kPad * 2 - 2;
    const int lh = line_h();
    lv_obj_set_pos(g_head, 0, 0);
    lv_obj_set_size(g_head, content_w, lh);
    lv_obj_set_pos(g_rule, 0, lh + kRuleGap);
    lv_obj_set_size(g_rule, content_w, kRuleH);
    lv_obj_set_pos(g_cands, 0, lh + kRuleGap + kRuleH + kRuleGap);
    lv_obj_set_size(g_cands, content_w, lh);

    place(ta, box_w, bar_h(), screen_w, screen_h);
    lv_obj_move_foreground(g_bar);
}
