#include "md_render.h"

#include "markdown.h"

// 折行量(lv_text_get_next_line)不在 LVGL 的公开头里,但自己排版非用不可 ——
// pjournal 的 app_ui.cpp 和 flomo 也都是这么直接引的。
#include <src/misc/lv_text_private.h>

#include <algorithm>
#include <string>
#include <vector>

namespace {

MdFonts g_fonts;

struct MdPiece {
    int row = 0, x = 0, w = 0, lo = 0, hi = 0;
    const lv_font_t *font = nullptr;
    bool faux_bold = false;
    MdStyle st;
};

}  // namespace

struct MdBlock {
    lv_obj_t *bubble = nullptr;
    lv_obj_t *content = nullptr;
    std::vector<lv_obj_t *> labels;
    std::vector<lv_obj_t *> rules;
    std::vector<lv_area_t> boxes;      // 反白(==高亮==)底块
    std::vector<lv_area_t> dots;       // 着重号
    std::vector<lv_area_t> waves;      // 《书名》波浪线
    std::vector<lv_area_t> code_rects; // 代码围栏整行底色
    MdTheme th {};
    int max_w = 0;   // 排布时允许的最大外框宽(每次都从这里重新收敛)
    int width = 0;
    int pad = 0;
    int text_w = 0;
    int height = 0;
    int line_space = 0;
    int letter_h = 0;
    int line_h = 0;
};

void md_set_fonts(const MdFonts &f) { g_fonts = f; }

namespace {

const lv_font_t *base_font() {
    return g_fonts.regular ? g_fonts.regular : lv_font_default();
}

// 行内样式 → 实际字体。faux_bold 表示这一片要靠「再描一遍、偏移 1px」补粗:
// FreeType 位图模式不支持把字形加粗,伪粗体只能自己画两遍。
const lv_font_t *style_font(const MdStyle &st, bool &faux_bold) {
    faux_bold = false;
    const lv_font_t *base = base_font();
    const lv_font_t *ital = g_fonts.italic ? g_fonts.italic : base;
    if(st.bold) {
        if(g_fonts.bold) return g_fonts.bold;
        faux_bold = true;
        return st.italic ? ital : base;
    }
    return st.italic ? ital : base;
}

MdStyle runs_style_at(const std::vector<MdRun> &runs, int at) {
    for(const auto &r : runs) {
        if(at < r.lo) break;
        if(at < r.hi) return r.st;
    }
    return MdStyle {};
}

void layout_line(const std::string &disp, const std::vector<MdRun> &runs, int letter_space, int max_w,
                 std::vector<MdPiece> &out) {
    out.clear();
    if(max_w < 1) max_w = 1;
    int n = (int)disp.size();
    int row = 0, x = 0, i = 0;
    while(i < n) {
        MdStyle st = runs_style_at(runs, i);
        bool faux = false;
        const lv_font_t *f = style_font(st, faux);
        int seg_end = n;
        for(const auto &r : runs) {
            if(r.lo > i && r.lo < seg_end) seg_end = r.lo;
            if(r.hi > i && r.hi < seg_end) seg_end = r.hi;
        }
        while(i < seg_end) {
            int avail = max_w - x;
            if(avail < 1) {
                ++row;
                x = 0;
                avail = max_w;
            }
            uint32_t len = lv_text_get_next_line(disp.c_str() + i, f, letter_space, (uint32_t)avail,
                                                 NULL, LV_TEXT_FLAG_NONE);
            if(len == 0 || (int)len > seg_end - i) len = (uint32_t)(seg_end - i);
            if(len == 0) len = (uint32_t)(md_utf8_step(disp, (size_t)i) - (size_t)i);
            if(len == 0) break;
            int wpx = (int)lv_text_get_width(disp.c_str() + i, len, f, letter_space);
            if(wpx > avail && x > 0) {
                ++row;
                x = 0;
                continue;
            }
            out.push_back({row, x, wpx, i, i + (int)len, f, faux, st});
            i += (int)len;
            x += wpx;
            if(x >= max_w) {
                ++row;
                x = 0;
            }
        }
    }
}

// 周期 8px、振幅 2px 的三角波,画在字下。
void push_wave(int x, int y, int w, std::vector<lv_area_t> &out) {
    for(int dx = 0; dx < w; dx += 2) {
        int ph = dx & 7;
        int dy = ph < 2 ? 0 : (ph < 4 ? 1 : (ph < 6 ? 2 : 1));
        int x2 = (dx + 1 < w) ? x + dx + 1 : x + dx;
        out.push_back({x + dx, y + dy, x2, y + dy + 1});
    }
}

// 一行的反白底块与着重号小方点。样式色统一取气泡的前景色。
void push_deco(MdBlock *b, const std::string &disp, const std::vector<MdPiece> &pieces, int line_y) {
    for(const MdPiece &q : pieces) {
        if(q.hi <= q.lo) continue;
        int ry = line_y + q.row * b->line_h;
        int extra = q.faux_bold ? 1 : 0;
        if(q.st.invert) b->boxes.push_back({q.x, ry, q.x + q.w + extra - 1, ry + b->letter_h - 1});
        if(q.st.wavy) push_wave(q.x, ry + b->letter_h - 3, q.w + extra, b->waves);
        if(q.st.emph) {
            // 落在字脚下面:基线再往下一个 descent,正好压住 em 框下沿
            int dy = ry + b->letter_h + 1;
            for(int k = q.lo; k < q.hi;) {
                size_t n = md_utf8_step(disp, (size_t)k);
                if(disp[k] != ' ') {
                    int w0 = (int)lv_text_get_width(disp.c_str() + q.lo, (uint32_t)(k - q.lo), q.font,
                                                    0);
                    int w1 = (int)lv_text_get_width(disp.c_str() + q.lo, (uint32_t)((int)n - q.lo),
                                                    q.font, 0);
                    int cx = q.x + w0 + (w1 - w0 - 3) / 2;
                    b->dots.push_back({cx, dy, cx + 2, dy + 1});
                }
                k = (int)n;
            }
        }
    }
}

void block_draw_deco(lv_event_t *e) {
    lv_layer_t *layer = lv_event_get_layer(e);
    if(!layer) return;
    lv_obj_t *o = lv_event_get_current_target_obj(e);
    if(!o) return;
    MdBlock *b = (MdBlock *)lv_obj_get_user_data(o);
    if(!b) return;
    lv_area_t org;
    lv_obj_get_coords(o, &org);

    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.radius = 0;
    dsc.border_width = 0;
    dsc.bg_opa = LV_OPA_COVER;

    auto blit = [&](const std::vector<lv_area_t> &tbl) {
        for(const lv_area_t &a : tbl) {
            lv_area_t r {a.x1 + org.x1, a.y1 + org.y1, a.x2 + org.x1, a.y2 + org.y1};
            lv_draw_rect(layer, &dsc, &r);
        }
    };
    dsc.bg_color = b->th.code_bg;
    blit(b->code_rects);
    dsc.bg_color = b->th.fg;
    blit(b->boxes);
    blit(b->waves);
    blit(b->dots);
}

lv_obj_t *label_in(MdBlock *b, int idx, const lv_font_t *font) {
    lv_obj_t *o = idx < (int)b->labels.size() ? b->labels[idx] : nullptr;
    if(!o) {
        o = lv_label_create(b->content);
        // 排版已经算好了,标签只负责把这一小段画出来,不能再让它自己折行。
        lv_label_set_long_mode(o, LV_LABEL_LONG_CLIP);
        lv_obj_set_style_pad_all(o, 0, 0);
        lv_obj_set_style_border_width(o, 0, 0);
        lv_obj_set_style_shadow_width(o, 0, 0);
        lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
        b->labels.push_back(o);
    }
    // 字体随片段变(粗体/斜体/正体),复用的标签必须重设,否则上一帧的字形会留在原地。
    lv_obj_set_style_text_font(o, font, 0);
    lv_obj_set_style_text_letter_space(o, 0, 0);
    lv_obj_set_style_text_line_space(o, b->line_space, 0);
    return o;
}

lv_obj_t *rule_in(MdBlock *b, int idx) {
    if(idx < (int)b->rules.size()) return b->rules[idx];
    lv_obj_t *o = lv_obj_create(b->content);
    lv_obj_set_style_radius(o, 0, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_set_style_shadow_width(o, 0, 0);
    lv_obj_set_style_bg_color(o, b->th.muted, 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    b->rules.push_back(o);
    return o;
}

// ``` 围栏的行号标记:围栏本身也是 rule,内容和后面的正文要区别对待。
void code_flags(const std::vector<std::string> &lines, std::vector<char> &in_code) {
    in_code.assign(lines.size(), 0);
    bool code = false;
    for(size_t i = 0; i < lines.size(); ++i) {
        size_t lead = 0;
        while(lead < lines[i].size() && lines[i][lead] == ' ') lead++;
        bool fence = lines[i].compare(lead, 3, "```") == 0 || lines[i].compare(lead, 3, "~~~") == 0;
        in_code[i] = code ? 1 : 0;
        if(fence) code = !code;
    }
}

}  // namespace

MdBlock *md_block_create(lv_obj_t *parent, const MdTheme &th, int width, int pad) {
    MdBlock *b = new MdBlock();
    b->th = th;
    b->max_w = width;
    b->width = width;
    b->pad = pad;
    b->text_w = width - 2 * pad;
    if(b->text_w < 32) b->text_w = 32;

    const lv_font_t *font = base_font();
    b->letter_h = lv_font_get_line_height(font);
    b->line_space = b->letter_h / 5;   // 行距跟着行高走,换字号不用另配
    b->line_h = b->letter_h + b->line_space;

    b->bubble = lv_obj_create(parent);
    lv_obj_set_size(b->bubble, width, b->letter_h + 2 * pad);
    lv_obj_set_style_radius(b->bubble, pad, 0);
    lv_obj_set_style_border_width(b->bubble, 0, 0);
    lv_obj_set_style_pad_all(b->bubble, 0, 0);
    lv_obj_set_style_shadow_width(b->bubble, 0, 0);
    lv_obj_set_style_bg_color(b->bubble, th.bubble, 0);
    lv_obj_set_style_bg_opa(b->bubble, LV_OPA_COVER, 0);
    lv_obj_remove_flag(b->bubble, LV_OBJ_FLAG_SCROLLABLE);

    b->content = lv_obj_create(b->bubble);
    lv_obj_set_pos(b->content, pad, pad);
    lv_obj_set_size(b->content, b->text_w, b->letter_h);
    lv_obj_set_style_radius(b->content, 0, 0);
    lv_obj_set_style_border_width(b->content, 0, 0);
    lv_obj_set_style_pad_all(b->content, 0, 0);
    lv_obj_set_style_shadow_width(b->content, 0, 0);
    lv_obj_set_style_bg_opa(b->content, LV_OPA_TRANSP, 0);
    // 这一层只负责盛放排好的碎片,滚动由聊天列表做。它自己可滚动的话,伪粗体多出的
    // 1px 就会触发 AUTO 滚动条,在文字底部画出一条横贯整屏的灰线。
    lv_obj_remove_flag(b->content, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(b->content, block_draw_deco, LV_EVENT_DRAW_MAIN, nullptr);
    lv_obj_set_user_data(b->content, b);

    return b;
}

void md_block_destroy(MdBlock *b) {
    if(!b) return;
    if(b->bubble) lv_obj_delete(b->bubble);
    delete b;
}

lv_obj_t *md_block_obj(MdBlock *b) { return b ? b->bubble : nullptr; }
int md_block_height(MdBlock *b) { return b ? b->height : 0; }
int md_block_width(MdBlock *b) { return b ? b->width : 0; }
int md_block_text_width(MdBlock *b) { return b ? b->text_w : 0; }

void md_block_set_text(MdBlock *b, const std::string &md) {
    if(!b || !b->content) return;

    b->boxes.clear();
    b->dots.clear();
    b->waves.clear();
    b->code_rects.clear();
    // 每次都从允许的最大宽度重新排:上一轮可能按实际内容收窄过,拿收窄后的宽度去排
    // 会把折行位置一轮轮往左推。
    b->width = b->max_w;
    b->text_w = b->max_w - 2 * b->pad;

    MdDoc doc;
    md_split_caret(md, 0, doc);
    std::vector<char> in_code;
    code_flags(doc.lines, in_code);

    int used_w = 0;
    int y = 0, lbi = 0, rbi = 0;
    for(size_t i = 0; i < doc.lines.size(); ++i) {
        MdRender d = md_build_line(doc.lines[i], in_code[i] != 0, -1);

        if(d.rule) {
            lv_obj_t *o = rule_in(b, rbi++);
            lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_pos(o, 0, y + b->letter_h / 2 - 1);
            lv_obj_set_size(o, b->text_w, 2);
            used_w = b->text_w;   // 分隔线本来就该撑满
            y += b->line_h;
            continue;
        }

        std::string disp = d.text;
        std::vector<MdRun> druns = d.runs;
        if(d.heading) {
            // 前缀的图标不在 runs 里,单独补一段;整行一律走粗体。
            for(MdRun &r : druns) r.st.bold = true;
            if(druns.empty()) {
                MdRun r;
                r.lo = 0;
                r.hi = (int)disp.size();
                r.st.bold = true;
                druns.push_back(r);
            } else {
                druns.front().lo = 0;
                druns.back().hi = (int)disp.size();
            }
        }

        if(in_code[i]) {
            // 代码行整行一块底色,文字用强调色,和正文分开
            b->code_rects.push_back({0, y, b->text_w - 1, y + b->line_h - 1});
        }

        std::vector<MdPiece> pieces;
        layout_line(disp, druns, 0, b->text_w, pieces);
        int rows = 1;
        for(const MdPiece &q : pieces)
            if(q.row + 1 > rows) rows = q.row + 1;
        int h = rows * b->line_h;

        lv_color_t color = d.heading ? b->th.heading : (d.muted ? b->th.muted : b->th.fg);
        if(in_code[i]) color = b->th.accent;

        push_deco(b, disp, pieces, y);

        for(const MdPiece &q : pieces) {
            int pw = b->text_w - q.x;
            if(pw < 1) pw = 1;
            if(q.x + q.w > used_w) used_w = q.x + q.w;
            std::string seg = disp.substr((size_t)q.lo, (size_t)(q.hi - q.lo));
            uint32_t decor = LV_TEXT_DECOR_NONE;
            if(q.st.underline) decor |= LV_TEXT_DECOR_UNDERLINE;
            if(q.st.strike) decor |= LV_TEXT_DECOR_STRIKETHROUGH;
            int nlab = q.faux_bold ? 2 : 1;
            for(int k = 0; k < nlab; ++k) {
                lv_obj_t *o = label_in(b, lbi++, q.font);
                lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
                lv_obj_set_pos(o, q.x + k, y + q.row * b->line_h);
                lv_obj_set_size(o, pw, b->letter_h);
                lv_label_set_text(o, seg.c_str());
                lv_obj_set_style_text_decor(o, (lv_text_decor_t)decor, 0);
                lv_obj_set_style_text_color(o, q.st.invert ? b->th.bubble : color, 0);
            }
        }
        y += h;
    }

    for(int k = lbi; k < (int)b->labels.size(); ++k) lv_obj_add_flag(b->labels[k], LV_OBJ_FLAG_HIDDEN);
    for(int k = rbi; k < (int)b->rules.size(); ++k) lv_obj_add_flag(b->rules[k], LV_OBJ_FLAG_HIDDEN);

    if(y < b->letter_h) y = b->letter_h;
    // 气泡收到实际用到的宽度(短消息不该占满整屏),但不能超过允许的最大宽度。
    if(used_w < b->letter_h) used_w = b->letter_h;
    int new_w = used_w + 2 * b->pad;
    if(new_w > b->max_w) new_w = b->max_w;
    b->width = new_w;
    b->text_w = new_w - 2 * b->pad;
    b->height = y + 2 * b->pad;
    lv_obj_set_size(b->bubble, b->width, b->height);
    lv_obj_set_height(b->content, y);
    lv_obj_set_width(b->content, b->text_w);
}
