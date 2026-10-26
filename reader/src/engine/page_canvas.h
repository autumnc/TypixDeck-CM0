#pragma once

// 把 FreeInkBook 排好的一页画成彩色像素。
//
// 上游的 PageRenderer::renderText 是写给 1bpp/灰度墨水屏的:墨水像素只有「黑/
// 白」两种处置,颜色是编译期定死的。这里换掉最后一层 —— 同样的走笔顺序
// (kerning → fontFor → rasterize → 逐像素 blend → advance),但把 8 位覆盖率
// 混进一张 32 位彩色位图,墨色和纸色由调用方给。于是换主题、换颜色都是零成本。
//
// 这块不依赖 LVGL,主机上能直接跑(测试里把画好的位图写成 PPM 就能用眼睛看)。
// 交给 lv_canvas 用时按 ARGB8888 解释:每像素 4 字节,顺序 B,G,R,A —— 正是
// lv_color32_t 的字段声明顺序。

#include <cstdint>
#include <string>

#include "layout/ChapterLayout.h"
#include "render/TtfFont.h"

namespace reader {

// 首地址 + 几何。stride 是每行字节数;紧排的位图就是 width * 4。
struct CanvasBuffer {
    uint8_t *pixels = nullptr;
    int width = 0;
    int height = 0;
    int stride = 0;
};

inline CanvasBuffer canvas_buffer(uint8_t *pixels, int width, int height) {
    return CanvasBuffer{pixels, width, height, width * 4};
}

// 0xRRGGBB。alpha 一律写满 —— 整页是不透明的,不需要 LVGL 再跟我们合成。
struct CanvasColors {
    uint32_t ink = 0x000000;
    uint32_t paper = 0xFFFFFF;
};

void canvas_fill(const CanvasBuffer &canvas, uint32_t color);

// 一个字在画布上的格子。charIndex 是章内字符偏移,和 Page::charStart 同一坐标,
// 所以重排(换字号、换字体)之后同一个偏移还是同一个字,格子重新算一遍就对上了。
struct CharBox {
    uint32_t charIndex;
    int16_t x, x2;        // 横向的格子 [x, x2)
    int16_t top, bottom;  // 行盒;上下比整行高各收一点,相邻行的底色才不会连成一片
};

// 逐字几何的落地缓冲。调用方给一块数组,画的时候顺带填满。画一页可能上万次
// 写入,所以是裸指针 + 容量,不走 std::vector —— 这块不依赖 LVGL,主机上直接跑。
struct CharGeometry {
    CharBox *boxes = nullptr;
    uint32_t capacity = 0;
    uint32_t count = 0;  // 出参:实际填了几个(撞到容量就停在这儿)
};

// 要预先涂底色的字符区间,闭区间 [start, end],章内字符偏移。
struct HighlightSpan {
    uint32_t start;
    uint32_t end;
};

// 页面上的方框,坐标和 CharBox 同一套(以页面左上角为原点)。
struct CharRect {
    int16_t x, y;  // 左上角
    int16_t w, h;
};

// 找 (x, y) 落在哪个字上,返回章内字符偏移;落在页边距上就给最近的那个字,几何表
// 是空的时候返回 -1。
//
// 竖直方向优先、横向其次:先挑出「落在同一条线上」的格子(点在行距那道空当里就退
// 到最近的一行),再在那一行里挑横向最近的。所以点在行末之后拿到的是行末那个字,
// 点在正文下面拿到的是最后一个字。
int32_t canvas_char_at(const CharGeometry &geometry, int x, int y);

// 把 [from, to] 这段字的外框按行合并写进 out(容量 cap),返回写了几行 —— 一行
// 一个框。同一行的字必须合并,不能逐字给:两端对齐时词间空格被排进分段之间的
// 「洞」里,没有任何 run 画它,逐字拼出来的高亮会断在词与词之间。from/to 反着给
// 也行。容量不够就写到满为止。
uint32_t canvas_char_rects(const CharGeometry &geometry, uint32_t from, uint32_t to, CharRect *out,
                           uint32_t cap);

// 从 at 这个字往上(dir=-1)或往下(dir=+1)挪一行,横向尽量对齐 —— 列的取法和
// canvas_char_at 一样(横向最近的)。没有相邻行(已经在头/尾)返回 -1。键盘选字
// 的上下键靠它。
int32_t canvas_char_line(const CharGeometry &geometry, uint32_t at, int dir);

// 把一页里 [from, to] 这段字的原文抄出来(章内字符偏移,闭区间)。划线笔记要存
// 一份选中的原文 —— 列表得直接显示它,不能指望重排之后再回正文里取那一段。
//
// 两端对齐排掉的那些词间空格谁的 run 都不含,抄出来会粘成 "Thequickbrown",所以
// 发现同一行上前后两格之间空出一截就补一个空格,换了行就补一个换行。
std::string canvas_page_text(const freeink::book::Page &page,
                             freeink::book::FontChainSet &fonts, uint32_t from, uint32_t to);

// 画一页时的可选项。不给就是纯画正文,和以前一样。
struct PageDrawOptions {
    // 划线的底色。0 = 不画划线(spans 也就没人看)。
    uint32_t highlight = 0;
    const HighlightSpan *spans = nullptr;
    uint32_t spanCount = 0;
    // 逐字几何的输出。给 nullptr 就只是多花点时间看有没有划线。
    CharGeometry *geometry = nullptr;
};

// 画一页的正文。返回没能栅格化出来的码点数(它们照旧占宽度,只是不留墨 ——
// 也就是「缺字」,调用方可以据此提示换字体)。
uint32_t canvas_draw_page_text(const freeink::book::Page &page,
                               freeink::book::FontChainSet &fonts,
                               const CanvasBuffer &canvas,
                               const CanvasColors &colors,
                               uint32_t *firstMissingOut = nullptr,
                               const PageDrawOptions *options = nullptr);

}  // namespace reader
