#include "engine/page_canvas.h"

#include <cstring>
#include <string>

namespace reader {

namespace {

// 和上游 PageRenderer 里那份逐字一致:坏的/截断的 UTF-8 也给出一个码点,不会
// 停住 —— 排版已经过滤过一遍了,这里只是重放。
uint32_t decode_utf8(const char *text, uint32_t len, uint32_t &i) {
    const uint8_t b0 = static_cast<uint8_t>(text[i]);
    uint32_t cp = b0;
    uint32_t extra = 0;
    if(b0 >= 0xF0) {
        cp = b0 & 0x07;
        extra = 3;
    } else if(b0 >= 0xE0) {
        cp = b0 & 0x0F;
        extra = 2;
    } else if(b0 >= 0xC0) {
        cp = b0 & 0x1F;
        extra = 1;
    }
    ++i;
    while(extra > 0 && i < len && (static_cast<uint8_t>(text[i]) & 0xC0) == 0x80) {
        cp = (cp << 6) | (static_cast<uint8_t>(text[i]) & 0x3F);
        ++i;
        --extra;
    }
    return cp;
}

// 一行里三通道的墨色,预先拆好省得每个像素都移位。
struct Ink {
    uint8_t b, g, r;
};

Ink unpack(uint32_t rgb) {
    return Ink{static_cast<uint8_t>(rgb & 0xFF), static_cast<uint8_t>((rgb >> 8) & 0xFF),
               static_cast<uint8_t>((rgb >> 16) & 0xFF)};
}

// 把一格 8 位覆盖率混进目标像素。对着纸色反复混合就是「越描越黑」,255 时直接
// 落墨 —— 合成粗体的第二次描边压在笔画上正好是幂等的,和上游取更黑一个效果。
inline void blend(uint8_t *dst, const Ink &ink, uint8_t coverage) {
    if(coverage == 0) return;
    if(coverage == 255) {
        dst[0] = ink.b;
        dst[1] = ink.g;
        dst[2] = ink.r;
        return;
    }
    const uint32_t inv = 255u - coverage;
    dst[0] = static_cast<uint8_t>((dst[0] * inv + ink.b * coverage) / 255u);
    dst[1] = static_cast<uint8_t>((dst[1] * inv + ink.g * coverage) / 255u);
    dst[2] = static_cast<uint8_t>((dst[2] * inv + ink.r * coverage) / 255u);
}

// 铺一块不透明的纯色底(划线用)。
void fill_rect(const CanvasBuffer &canvas, const Ink &ink, int32_t x0, int32_t top, int32_t x1,
               int32_t bottom) {
    if(x0 < 0) x0 = 0;
    if(top < 0) top = 0;
    if(x1 > canvas.width) x1 = canvas.width;
    if(bottom > canvas.height) bottom = canvas.height;
    for(int32_t y = top; y < bottom; ++y) {
        uint8_t *row = canvas.pixels + static_cast<size_t>(y) * canvas.stride;
        for(int32_t x = x0; x < x1; ++x) {
            uint8_t *dst = row + static_cast<size_t>(x) * 4;
            dst[0] = ink.b;
            dst[1] = ink.g;
            dst[2] = ink.r;
            dst[3] = 0xFF;
        }
    }
}

bool covered(const HighlightSpan *spans, uint32_t count, uint32_t index) {
    for(uint32_t s = 0; s < count; ++s)
        if(index >= spans[s].start && index <= spans[s].end) return true;
    return false;
}

// 按落墨顺序走一个 run 里的每个字形,把 (码点, 章内字符偏移, 格子左右沿) 交给
// cb。划线底色必须先于整页的墨落下去(不然补词间空隙时会把前一个字的笔锋盖掉),
// 所以要分两趟:一趟铺底色 + 记几何,一趟落墨。两趟共用这一个走法,笔位才会严丝
// 合缝地落在同一处。
template <typename Fn>
void walk_run(const freeink::book::PageTextRun &run, freeink::book::FontChain &fonts, Fn &&cb) {
    int32_t pen_x = run.x;
    uint32_t i = 0;
    uint32_t prev = 0;
    uint32_t glyph = 0;
    while(i < run.len) {
        const uint32_t cp = decode_utf8(run.text, run.len, i);
        if(prev != 0) pen_x += fonts.kerning(prev, cp, run.sizePx, run.styleFlags);
        const int32_t x0 = pen_x;
        pen_x += fonts.advance(cp, run.sizePx, run.styleFlags);
        cb(cp, run.charStart + glyph, x0, pen_x);
        prev = cp;
        ++glyph;
    }
}

// 一行字在画布上的上下沿。整行高会让相邻两行的底色连成一片,上下各收一点。
void line_box(const freeink::book::PageTextRun &run, freeink::book::FontChain &fonts, int32_t &top,
              int32_t &bottom) {
    const int32_t pad = run.sizePx / 10 + 1;
    top = run.baselineY - fonts.ascent(run.sizePx) + pad;
    bottom = top + fonts.lineHeight(run.sizePx) - pad * 2;
}

// 竖直方向优先、横向其次地找平面上最近的一格。两个距离打包成一个数比较,比分开比
// 省事:竖直距离放高位,横向距离再近也不会把「下一行的第一个字」顶到「这一行的最后
// 一个字」前面去。only 非空时只在这一行里找(上下键换行用)。
const CharBox *nearest_box(const CharGeometry &geometry, int x, int y, bool whole_line,
                           int16_t line_top, int16_t line_bottom) {
    const CharBox *best = nullptr;
    long best_score = 0;
    for(uint32_t i = 0; i < geometry.count; ++i) {
        const CharBox &b = geometry.boxes[i];
        if(!whole_line && (b.top != line_top || b.bottom != line_bottom)) continue;
        long v = 0;
        if(y < b.top) v = (long)b.top - y;
        else if(y > b.bottom) v = (long)y - b.bottom;
        long h = 0;
        if(x < b.x) h = (long)b.x - x;
        else if(x > b.x2) h = (long)x - b.x2;
        const long score = (v << 24) | h;
        if(best == nullptr || score < best_score) {
            best = &b;
            best_score = score;
        }
    }
    return best;
}

// 一个码点编回 UTF-8。抄原文用 —— 手里只有码点,存下去得是能直接显示的字节。
void append_utf8(std::string &out, uint32_t cp) {
    if(cp < 0x80) {
        out += (char)cp;
    } else if(cp < 0x800) {
        out += (char)(0xC0 | (cp >> 6));
        out += (char)(0x80 | (cp & 0x3F));
    } else if(cp < 0x10000) {
        out += (char)(0xE0 | (cp >> 12));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    } else {
        out += (char)(0xF0 | (cp >> 18));
        out += (char)(0x80 | ((cp >> 12) & 0x3F));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    }
}

}  // namespace

int32_t canvas_char_at(const CharGeometry &geometry, int x, int y) {
    if(geometry.boxes == nullptr || geometry.count == 0) return -1;
    const CharBox *best = nearest_box(geometry, x, y, true, 0, 0);
    return best != nullptr ? (int32_t)best->charIndex : -1;
}

int32_t canvas_char_line(const CharGeometry &geometry, uint32_t at, int dir) {
    if(geometry.boxes == nullptr || geometry.count == 0 || dir == 0) return -1;
    // 先找到 at 自己在哪一格 —— 换行要从它这一行出发。
    const CharBox *from = nullptr;
    for(uint32_t i = 0; i < geometry.count && from == nullptr; ++i)
        if(geometry.boxes[i].charIndex == at) from = &geometry.boxes[i];
    if(from == nullptr) return -1;

    // 相邻行的判据和划线断行用的是同一套:上下沿一样就是同一行。往上就找 top 最
    // 大的「比本行还高」的那一行,往下对称。
    int16_t line_top = 0, line_bottom = 0;
    bool found = false;
    for(uint32_t i = 0; i < geometry.count; ++i) {
        const CharBox &b = geometry.boxes[i];
        if(b.top == from->top && b.bottom == from->bottom) continue;  // 本行
        if(dir < 0) {
            if(b.top >= from->top) continue;
            if(!found || b.top > line_top) {
                line_top = b.top;
                line_bottom = b.bottom;
                found = true;
            }
        } else {
            if(b.bottom <= from->bottom) continue;
            if(!found || b.bottom < line_bottom) {
                line_top = b.top;
                line_bottom = b.bottom;
                found = true;
            }
        }
    }
    if(!found) return -1;

    // 横向按这一格的中心对齐 —— 比例字体里上下两行的字宽不一样,按左沿对会越走越歪。
    const CharBox *best =
        nearest_box(geometry, (from->x + from->x2) / 2, from->top, false, line_top, line_bottom);
    return best != nullptr ? (int32_t)best->charIndex : -1;
}

uint32_t canvas_char_rects(const CharGeometry &geometry, uint32_t from, uint32_t to, CharRect *out,
                           uint32_t cap) {
    if(out == nullptr || cap == 0 || geometry.boxes == nullptr || geometry.count == 0) return 0;
    if(from > to) {
        const uint32_t swap = from;
        from = to;
        to = swap;
    }

    // 上下沿一样就说明还是同一行,把攒着的往两头撑开。换行或者这一格不在选里,
    // 都得先把攒着的那一行交出去。
    uint32_t count = 0;
    bool building = false;
    int32_t left = 0, right = 0;
    int16_t top = 0, bottom = 0;
    for(uint32_t i = 0; i < geometry.count; ++i) {
        const CharBox &b = geometry.boxes[i];
        const bool selected = b.charIndex >= from && b.charIndex <= to;
        if(building && (!selected || b.top != top || b.bottom != bottom)) {
            building = false;
            if(count < cap) {
                out[count].x = (int16_t)left;
                out[count].y = top;
                out[count].w = (int16_t)(right - left);
                out[count].h = (int16_t)(bottom - top);
                ++count;
            }
        }
        if(!selected) continue;
        if(!building) {
            building = true;
            left = b.x;
            right = b.x2;
            top = b.top;
            bottom = b.bottom;
        } else {
            if(b.x < left) left = b.x;
            if(b.x2 > right) right = b.x2;
        }
    }
    if(building && count < cap) {
        out[count].x = (int16_t)left;
        out[count].y = top;
        out[count].w = (int16_t)(right - left);
        out[count].h = (int16_t)(bottom - top);
        ++count;
    }
    return count;
}

std::string canvas_page_text(const freeink::book::Page &page,
                             freeink::book::FontChainSet &fonts, uint32_t from, uint32_t to) {
    std::string out;
    if(page.runs == nullptr) return out;
    if(from > to) {
        const uint32_t swap = from;
        from = to;
        to = swap;
    }

    // 一格一格里抄。两格之间要补一个分隔符:同一行上空出一截就是被两端对齐排掉的
    // 那个词间空格,换了基准线就是换行。不补的话抄出来是 "Thequickbrown"。
    //
    // 「空出一截」得有个门槛 —— 段内的字距调整也会让笔位往后空一两个像素,那不是
    // 空格。真被排掉的空格有一个词的宽度(四分之一字号)打底,拿它当界绰绰有余。
    bool has_prev = false;
    int32_t prev_x2 = 0;
    int16_t prev_baseline = 0;
    for(uint16_t r = 0; r < page.runCount; ++r) {
        const freeink::book::PageTextRun &run = page.runs[r];
        const int32_t gap_px = run.sizePx / 4;
        walk_run(run, fonts.forId(run.fontId),
                 [&](uint32_t cp, uint32_t index, int32_t x0, int32_t x1) {
            if(index < from || index > to) {
                has_prev = false;
                return;
            }
            if(has_prev) {
                if(run.baselineY != prev_baseline) out += '\n';
                else if(prev_x2 + gap_px < x0) out += ' ';
            }
            append_utf8(out, cp);
            has_prev = true;
            prev_x2 = x1;
            prev_baseline = run.baselineY;
        });
    }
    return out;
}

void canvas_fill(const CanvasBuffer &canvas, uint32_t color) {
    if(canvas.pixels == nullptr || canvas.width <= 0 || canvas.height <= 0) return;
    const Ink ink = unpack(color);
    const uint32_t word = (uint32_t)0xFFu << 24 | (uint32_t)ink.r << 16 |
                          (uint32_t)ink.g << 8 | ink.b;
    if(canvas.stride == canvas.width * 4) {
        uint32_t *dst = reinterpret_cast<uint32_t *>(canvas.pixels);
        const size_t count = static_cast<size_t>(canvas.width) * canvas.height;
        for(size_t i = 0; i < count; ++i) dst[i] = word;
        return;
    }
    for(int y = 0; y < canvas.height; ++y) {
        uint32_t *row = reinterpret_cast<uint32_t *>(canvas.pixels +
                                                     static_cast<size_t>(y) * canvas.stride);
        for(int x = 0; x < canvas.width; ++x) row[x] = word;
    }
}

uint32_t canvas_draw_page_text(const freeink::book::Page &page,
                               freeink::book::FontChainSet &fonts,
                               const CanvasBuffer &canvas,
                               const CanvasColors &colors,
                               uint32_t *firstMissingOut,
                               const PageDrawOptions *options) {
    using freeink::book::GlyphBitmap;
    using freeink::book::PageTextRun;
    using freeink::book::RenderFont;
    using freeink::book::StyleBold;

    if(canvas.pixels == nullptr || canvas.width <= 0 || canvas.height <= 0) return 0;
    const Ink ink = unpack(colors.ink);
    const Ink highlight = unpack(options != nullptr ? options->highlight : 0u);
    const HighlightSpan *spans = options != nullptr ? options->spans : nullptr;
    const uint32_t spanCount = options != nullptr ? options->spanCount : 0u;
    CharGeometry *geometry = options != nullptr ? options->geometry : nullptr;
    if(geometry != nullptr) geometry->count = 0;

    // 一、铺划线底色 + 记逐字几何。两端对齐时词间空格被排进分段之间的「洞」里,没有
    // 任何 run 画它,所以同一条划线上相邻两段之间要靠上一格的右沿把那段补上,不然
    // 划线断在词与词之间。洞里的字得真在划线上才补 —— 两条各画各的划线之间也隔着
    // 空格,不该被连成一条。
    if(spanCount > 0) {
        bool prev_valid = false;
        int32_t prev_x2 = 0;
        uint32_t prev_index = 0;
        int32_t prev_top = 0, prev_bottom = 0;
        for(uint16_t r = 0; r < page.runCount; ++r) {
            const PageTextRun &run = page.runs[r];
            freeink::book::FontChain &run_fonts = fonts.forId(run.fontId);
            int32_t top = 0, bottom = 0;
            line_box(run, run_fonts, top, bottom);
            walk_run(run, run_fonts,
                     [&](uint32_t cp, uint32_t index, int32_t x0, int32_t x1) {
                         (void)cp;
                         if(!covered(spans, spanCount, index)) {
                             prev_valid = false;
                             return;
                         }
                         if(prev_valid && prev_top == top && prev_bottom == bottom &&
                            prev_x2 < x0) {
                             bool bridge = true;
                             for(uint32_t c = prev_index + 1; bridge && c < index; ++c)
                                 if(!covered(spans, spanCount, c)) bridge = false;
                             if(bridge)
                                 fill_rect(canvas, highlight, prev_x2, top, x0, bottom);
                         }
                         fill_rect(canvas, highlight, x0, top, x1, bottom);
                         prev_valid = true;
                         prev_x2 = x1;
                         prev_index = index;
                         prev_top = top;
                         prev_bottom = bottom;
                     });
        }
    }

    // 二、落墨。逐字几何顺路捎出去 —— 界面上「点到的像素 → 章内第几个字」和
    // 「选中的字 → 方块」都要靠它,重排之后照着新的一页重算就是了。
    uint32_t missing = 0;
    for(uint16_t r = 0; r < page.runCount; ++r) {
        const PageTextRun &run = page.runs[r];
        freeink::book::FontChain &run_fonts = fonts.forId(run.fontId);
        int32_t pen_x = run.x;
        int32_t top = 0, bottom = 0;
        line_box(run, run_fonts, top, bottom);
        walk_run(run, run_fonts,
                 [&](uint32_t cp, uint32_t index, int32_t x0, int32_t x1) {
                     uint8_t face_flags = 0;
                     RenderFont *font = run_fonts.fontFor(cp, run.styleFlags, &face_flags);
                     const GlyphBitmap *glyph =
                         font != nullptr ? font->rasterize(cp, run.sizePx) : nullptr;
                     if(glyph == nullptr && cp != ' ' && cp != 0xA0) {
                         if(missing++ == 0 && firstMissingOut != nullptr) *firstMissingOut = cp;
                     }
                     if(glyph != nullptr && glyph->pixels != nullptr) {
                         // 有真粗体 face 就用它;没有就双次描边 +1px 合成一个,和上游
                         // PageRenderer 一样 —— 宽度不变,还是排版量出来的那个。
                         const int strikes = (run.styleFlags & StyleBold) != 0 &&
                                                 (face_flags & StyleBold) == 0
                                             ? 2
                                             : 1;
                         const int32_t origin_y = run.baselineY + glyph->yoff;
                         for(int s = 0; s < strikes; ++s) {
                             const int32_t origin_x = x0 + glyph->xoff + s;
                             for(uint16_t gy = 0; gy < glyph->height; ++gy) {
                                 const int32_t y = origin_y + gy;
                                 if(y < 0 || y >= canvas.height) continue;
                                 const uint8_t *src =
                                     glyph->pixels + static_cast<size_t>(gy) * glyph->width;
                                 uint8_t *dst_row = canvas.pixels +
                                                    static_cast<size_t>(y) * canvas.stride;
                                 for(uint16_t gx = 0; gx < glyph->width; ++gx) {
                                     const int32_t x = origin_x + gx;
                                     if(x < 0 || x >= canvas.width) continue;
                                     blend(dst_row + static_cast<size_t>(x) * 4, ink, src[gx]);
                                 }
                             }
                         }
                     }
                     if(geometry != nullptr && geometry->count < geometry->capacity) {
                         CharBox &box = geometry->boxes[geometry->count++];
                         box.charIndex = index;
                         box.x = static_cast<int16_t>(x0);
                         box.x2 = static_cast<int16_t>(x1);
                         box.top = static_cast<int16_t>(top);
                         box.bottom = static_cast<int16_t>(bottom);
                     }
                     pen_x = x1;
                 });
        if((run.styleFlags & freeink::book::StyleUnderline) != 0) {
            const int32_t y = run.baselineY + (run.sizePx >= 24 ? 3 : 2);
            const int32_t thickness = run.sizePx >= 28 ? 2 : 1;
            for(int32_t t = 0; t < thickness; ++t) {
                const int32_t row = y + t;
                if(row < 0 || row >= canvas.height) continue;
                uint8_t *dst_row = canvas.pixels + static_cast<size_t>(row) * canvas.stride;
                for(int32_t x = run.x; x < pen_x; ++x) {
                    if(x < 0 || x >= canvas.width) continue;
                    blend(dst_row + static_cast<size_t>(x) * 4, ink, 255);
                }
            }
        }
    }
    return missing;
}

}  // namespace reader
