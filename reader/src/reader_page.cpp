#include "reader_page.h"

#include "annotations.h"
#include "app.h"
#include "engine/book_engine.h"
#include "engine/page_canvas.h"
#include "engine/reader_font_set.h"
#include "file_util.h"
#include "font_manager.h"
#include "settings.h"
#include "theme.h"
#include "txt_import.h"
#include "ui.h"

#include "cache/PageCache.h"
#include "epub/ZipCatalog.h"
#include "layout/ChapterLayout.h"
#include "render/TtfFont.h"

#include <lvgl.h>
// lvgl.h 不导出这一支:canvas 的像素是我们自己写进缓冲区的,LVGL 那份图像缓存
// 不知道,得手动丢掉旧副本。用内部头是 LVGL 自己的 canvas/qrcode 也这么干的。
#include "src/misc/cache/lv_image_cache.h"

#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace reader_page {

namespace {

// 三块工作内存的上限。排版那块是峰值的大头(上游 LARGE 档固定缓冲就要 224 KB,
// 加上段落、行、run 的临时空间),给 1 MB 是「一本 1700 章的合集也够」的余量。
constexpr size_t kLayoutArenaBytes = 1024 * 1024;
constexpr size_t kParseArenaBytes = 320 * 1024;
// 页缓存写者的索引:8 字节/页 + 锚点表,几 KB 就够。
constexpr size_t kWriterArenaBytes = 64 * 1024;
// 页缓存读者的索引:同样 8 字节/页,常驻到这本书关掉为止,所以别太小。
constexpr size_t kIndexArenaBytes = 128 * 1024;
// 单页解码:一行 run 记录 + 文本,十几 KB 的量级。
constexpr size_t kPageArenaBytes = 256 * 1024;

// 一块只在首次用到时分配、之后反复复用的 arena 后备内存。内存块先于 arena 声明,
// 析构时 arena 先没、内存后没 —— 顺序反了就成悬空指针。
struct Backing {
    std::unique_ptr<uint8_t[]> mem;
    freeink::book::Arena arena;

    void ensure(size_t bytes) {
        if(!mem) {
            mem.reset(new uint8_t[bytes]);
            arena.init(mem.get(), bytes);
        }
        arena.reset();
    }
    void free_all() {
        mem.reset();
        arena.init(nullptr, 0);
    }
};

struct State {
    bool open = false;
    std::string error;

    reader::OpenBook book;
    // 默认链(用户设置的阅读字体)+ 书里 @font-face 自带的族。排版和渲染共用
    // 同一份,链的地址也就一直有效。
    reader::ReaderFontSet fonts;
    std::string language;
    std::string title;
    std::string author;
    // 用户打开的那条路径。TXT 的中间产物是 EPUB,但对外报的、存进最近列表和
    // 书签的还是原来的 .txt —— 用户认的是那个。
    std::string source_path;

    Backing layout_mem;
    Backing parse_mem;
    Backing writer_mem;
    Backing index_mem;
    Backing page_mem;

    freeink::book::PageCacheReader page_cache;
    std::string cache_name;
    uint32_t generation = 0;

    int spine = 0;
    int page = 0;
    int page_count = 0;

    lv_obj_t *canvas = nullptr;
    uint8_t *pixels = nullptr;
    int pixel_w = 0;
    int pixel_h = 0;
    int pixel_stride = 0;
    // 缓冲区里的内容自己保存着,只有换页/换主题/换尺寸才需要重画一次。
    bool canvas_dirty = true;

    // 当前页的逐字几何。和 pixels 一样长生命周期,只在重画那一页时刷新 ——
    // geom_spine/geom_page 记着它描述的是哪一章哪一页,-1 表示还没有。翻页时不清,
    // 靠这两个数对不上自然作废(重画之前问到就先说「没有」)。
    std::vector<reader::CharBox> boxes;
    uint32_t box_count = 0;
    int geom_spine = -1;
    int geom_page = -1;

    // 当前页上的同章脚注链接。和 boxes 一样在重画那一页时顺手抄下来 —— 引擎那份
    // 在 page_mem 里,下一次 readPage 就没了。同样按 geom_spine/geom_page 作废。
    std::vector<Pin> pins;

    // 当前章的划线。重画时从笔记文件里读一遍。
    std::vector<reader::HighlightSpan> spans;

    void forget_book() {
        page_cache = freeink::book::PageCacheReader{};
        cache_name.clear();
        generation = 0;
        open = false;
        spine = 0;
        page = 0;
        page_count = 0;
        canvas_dirty = true;
        boxes.clear();
        box_count = 0;
        geom_spine = -1;
        geom_page = -1;
        pins.clear();
        spans.clear();
        title.clear();
        language.clear();
        author.clear();
        source_path.clear();
        // 顺序要紧:页缓存的索引和 OpenBook 的目录表都指着 arena 里的字节,
        // 先把指向它们的对象拆掉,再放内存。字体这边内嵌族是从书里读出来的,
        // 一起撤掉。
        fonts.clear();
        book.close();
        index_mem.free_all();
        writer_mem.free_all();
        page_mem.free_all();
        parse_mem.free_all();
        layout_mem.free_all();
    }
};

State g;

int screen_w() { return lv_display_get_horizontal_resolution(nullptr); }
int screen_h() { return lv_display_get_vertical_resolution(nullptr); }

// 状态栏占掉的高度。关掉之后正文铺满整屏。
int bar_h() {
    if(!g_settings.show_status_bar()) return 0;
    return ui_line_h() + ui_px(12);
}

int view_w() { return screen_w(); }
int view_h() {
    const int h = screen_h() - bar_h();
    return h > 0 ? h : screen_h();
}

freeink::book::TextAlign parse_align(const std::string &value) {
    if(value == "left") return freeink::book::TextAlign::Left;
    if(value == "center") return freeink::book::TextAlign::Center;
    if(value == "right") return freeink::book::TextAlign::Right;
    return freeink::book::TextAlign::Justify;
}

freeink::book::LayoutParams make_params() {
    freeink::book::LayoutParams params;
    params.pageWidth = (int16_t)view_w();
    params.pageHeight = (int16_t)view_h();
    // 页边距不可能等于或超过半页宽,设置里给大了就在这里收住,不然排版会散架。
    int margin_x = g_settings.margin_px();
    const int max_margin_x = view_w() / 4;
    if(margin_x > max_margin_x) margin_x = max_margin_x;
    int margin_y = g_settings.margin_v_px();
    const int max_margin_y = view_h() / 4;
    if(margin_y > max_margin_y) margin_y = max_margin_y;
    params.marginLeft = params.marginRight = (int16_t)margin_x;
    params.marginTop = params.marginBottom = (int16_t)margin_y;
    params.baseSizePx = (uint16_t)g_settings.reading_font_size();
    params.font = &g.fonts.default_chain();
    // 书里点到 @font-face 声明的族时按族渲染;没点到的还是默认链。
    params.fonts = &g.fonts.chains();
    params.language = g.language.empty() ? "en" : g.language.c_str();
    params.lineSpacingPct = (uint16_t)g_settings.line_spacing_pct();
    params.paragraphSpacingPct = (uint16_t)g_settings.paragraph_spacing_pct();
    params.defaultAlign = parse_align(g_settings.text_align());
    params.embeddedStyles = true;
    params.focusReading = false;
    params.stylesheet = g.book.catalog().stylesheet();
    params.hyphenator = nullptr;
    return params;
}

// 挑阅读字体:设置里指定的优先,没设(或指了个不存在的)就退到「一支认中文的」。
// 正文用的是纯西文字体时,再挂一支认中文的当兜底,生僻字才不掉豆腐。
bool load_fonts() {
    std::string regular = g_settings.reading_font_file();
    if(regular.empty() || !file_exists(regular)) {
        regular = g_fonts.first_cjk_font();
        if(regular.empty()) regular = g_fonts.default_font_path();
    }
    if(regular.empty()) return false;

    std::string bold = g_settings.reading_font_bold_file();
    if(!bold.empty() && !file_exists(bold)) bold.clear();

    std::string fallback;
    if(!g_fonts.supports_cjk(regular)) {
        fallback = g_fonts.first_cjk_font();
        if(fallback == regular) fallback.clear();
    }
    return g.fonts.load_default(regular, bold, fallback);
}

// 书里 @font-face 自带的字体。得等书打开之后才读得到,所以单独一步 —— 挂不上
// 的族留空,那几段文字退回阅读字体,不影响别的。设置在「内嵌字体」里关掉就整
// 本都走阅读字体(FontChainSet 里没有族,forId 一律落回默认链)。
void load_embedded_fonts() {
    if(!g.book.is_open()) return;
    if(!g_settings.embedded_fonts()) return;
    g.parse_mem.ensure(kParseArenaBytes);
    g.fonts.load_embedded(g.book.source(), g.book.catalog(), g.parse_mem.arena);
}

bool build_chapter(int spine) {
    freeink::book::ZipEntry entry;
    if(g.book.catalog().spineEntry((size_t)spine, &entry) != freeink::book::BookStatus::Ok) {
        g.error = "这一章读不出来";
        return false;
    }
    std::string href;
    if(!g.book.spine_href((size_t)spine, &href)) {
        g.error = "这一章没有路径";
        return false;
    }

    const freeink::book::LayoutParams params = make_params();
    g.generation = freeink::book::layoutGenerationHash(params, g.fonts.fingerprint());
    char name[64];
    if(!freeink::book::pageCacheName((uint16_t)spine, g.generation, name, sizeof(name))) {
        g.error = "缓存名太长";
        return false;
    }
    g.cache_name = name;
    g.page_cache = freeink::book::PageCacheReader{};

    // 命中就白拿 —— 换字号/换字体后代次变了,这里自然落空,下面重建。
    g.index_mem.ensure(kIndexArenaBytes);
    if(g.page_cache.open(g.book.cache(), g.cache_name.c_str(), g.generation,
                         g.index_mem.arena) == freeink::book::BookStatus::Ok &&
       g.page_cache.pageCount() > 0) {
        g.page_count = (int)g.page_cache.pageCount();
        return true;
    }

    g.index_mem.arena.reset();
    g.writer_mem.ensure(kWriterArenaBytes);
    g.layout_mem.ensure(kLayoutArenaBytes);
    g.parse_mem.ensure(kParseArenaBytes);

    freeink::book::PageCacheWriter writer;
    if(!writer.begin(g.book.cache(), g.cache_name.c_str(), g.generation, g.writer_mem.arena)) {
        g.error = "建不了分页缓存";
        return false;
    }
    uint32_t pages = 0;
    uint32_t chars = 0;
    const freeink::book::BookStatus status = freeink::book::ChapterLayout::layout(
        g.book.source(), g.book.catalog().zip(), entry, href.c_str(), params, g.layout_mem.arena,
        writer, &pages, &chars, &g.parse_mem.arena);
    // 排版的工作内存到这儿就还掉 —— 页面已经落进缓存文件了。
    g.layout_mem.arena.reset();
    g.parse_mem.arena.reset();
    if(status != freeink::book::BookStatus::Ok) {
        g.error = std::string("排版失败:") +
                  freeink::book::bookStatusName(status);
        return false;
    }
    writer.setTotalChars(chars);
    if(!writer.finish()) {
        g.error = "分页缓存写不进去";
        return false;
    }

    g.index_mem.ensure(kIndexArenaBytes);
    if(g.page_cache.open(g.book.cache(), g.cache_name.c_str(), g.generation,
                         g.index_mem.arena) != freeink::book::BookStatus::Ok) {
        g.error = "分页缓存读不回来";
        return false;
    }
    g.page_count = (int)g.page_cache.pageCount();
    return g.page_count > 0;
}

// 一页能装多少字跟字号、屏幕尺寸都有关系,给死一个数总有被挤掉尾巴的时候 ——
// 字小、屏大的设备上能到四五千。撞到容量就翻倍整页重画一遍,一帧的代价换一个
// 不留死角。初值给够,现实中基本不会走到翻倍那一步。
constexpr size_t kPageBoxesMin = 8192;

// 把当前章的划线读成画布认的区间。笔记是每本书一个小文件,重画一页本来就要栅格化
// 上万个字形,这点文件 I/O 不算什么,所以不另做缓存 —— 也就没有「改了笔记忘了
// 让缓存失效」这种坑。
void load_spans() {
    g.spans.clear();
    for(const annotations::Mark &m : annotations::list(g.source_path)) {
        if(m.chapter != g.spine || m.char_len <= 0) continue;
        g.spans.push_back(
            {(uint32_t)m.char_start, (uint32_t)(m.char_start + m.char_len - 1)});
    }
}

// 划线的底色:纸色往强调色混三成半。直接用强调色太重,长文里一大片会把字压没;
// 混出来的深浅跟着主题走,十个主题不用各调一遍。
uint32_t highlight_color() {
    const ThemeDef &theme = theme_current();
    const int pct = 35;
    const int inv = 100 - pct;
    const uint32_t a = theme.paper;
    const uint32_t b = theme.accent;
    const uint32_t r = (uint32_t)(((int)((a >> 16) & 0xFF) * inv + (int)((b >> 16) & 0xFF) * pct) / 100);
    const uint32_t g = (uint32_t)(((int)((a >> 8) & 0xFF) * inv + (int)((b >> 8) & 0xFF) * pct) / 100);
    const uint32_t bl = (uint32_t)(((int)(a & 0xFF) * inv + (int)(b & 0xFF) * pct) / 100);
    return (r << 16) | (g << 8) | bl;
}

// 一次分页缓存打开 + 一次单页解码,别的什么都不做。
bool render_current_page(uint32_t *missing_out) {
    if(!g.canvas || g.pixels == nullptr) return false;
    const reader::CanvasBuffer canvas{g.pixels, g.pixel_w, g.pixel_h, g.pixel_stride};
    const ThemeDef &theme = theme_current();
    reader::CanvasColors colors;
    colors.ink = theme.ink;
    colors.paper = theme.paper;

    uint32_t missing = 0;
    g.page_mem.ensure(kPageArenaBytes);
    freeink::book::Page page{};
    const bool read =
        g.page_cache.readPage((uint32_t)g.page, g.page_mem.arena, &page) ==
        freeink::book::BookStatus::Ok;
    if(read) {
        load_spans();
        // 同章脚注链接:目标是本章的锚点表里解得出来的那些。page.links 指着
        // page_mem,所以就地抄进 pins。
        g.pins.clear();
        for(uint16_t i = 0; i < page.linkCount; ++i) {
            const freeink::book::PageLink &link = page.links[i];
            if(link.fragment == nullptr || link.fragment[0] == '\0') continue;
            uint32_t anchor_char = 0;
            if(!g.page_cache.charForAnchor(freeink::book::ZipCatalog::hashPath(link.fragment),
                                           &anchor_char)) {
                continue;
            }
            Pin pin;
            pin.fragment = link.fragment;
            pin.x = link.x;
            pin.y = link.y;
            pin.w = link.width;
            pin.h = link.height;
            g.pins.push_back(std::move(pin));
        }
        for(;;) {
            if(g.boxes.size() < kPageBoxesMin) g.boxes.resize(kPageBoxesMin);
            reader::CharGeometry geom{g.boxes.data(), (uint32_t)g.boxes.size(), 0};
            reader::PageDrawOptions options;
            options.highlight = highlight_color();
            options.spans = g.spans.empty() ? nullptr : g.spans.data();
            options.spanCount = (uint32_t)g.spans.size();
            options.geometry = &geom;

            reader::canvas_fill(canvas, colors.paper);
            missing = reader::canvas_draw_page_text(page, g.fonts.chains(), canvas, colors,
                                                    nullptr, &options);
            if(geom.count < geom.capacity) {
                g.box_count = geom.count;
                break;
            }
            g.boxes.resize(g.boxes.size() * 2);
        }
        g.geom_spine = g.spine;
        g.geom_page = g.page;
    } else {
        // 这一页读不出来:至少别留上一页的残影和几何。
        reader::canvas_fill(canvas, colors.paper);
        g.box_count = 0;
        g.pins.clear();
        g.geom_spine = -1;
        g.geom_page = -1;
    }

    // canvas 的内容是我们直接写进缓冲区的,LVGL 那份图像缓存不知道这事,
    // 得先让它丢掉旧副本再重画(和 lv_qrcode / lv_barcode 更新画布时一个套路)。
    lv_image_cache_drop(lv_canvas_get_draw_buf(g.canvas));
    lv_obj_invalidate(g.canvas);
    if(missing_out != nullptr) *missing_out = missing;
    return true;
}

void report_missing(uint32_t missing) {
    if(missing == 0) return;
    ui_notice("有 " + std::to_string(missing) + " 个字没有字形,换一支认中文的字体试试");
}

bool switch_chapter(int next_spine) {
    if(next_spine < 0 || (size_t)next_spine >= g.book.info().spine_count) return false;
    const int previous = g.spine;
    g.spine = next_spine;
    g.canvas_dirty = true;
    if(build_chapter(g.spine)) return true;
    // 新章打不开:退回原来那章重排一遍,免得停在一个空缓存上 —— 界面上就是
    // 「什么都没发生」,而不是白屏。
    g.spine = previous;
    g.page_count = 0;
    build_chapter(g.spine);
    return false;
}

}  // namespace

bool open(const std::string &path, int chapter, int char_offset) {
    close();
    g.open = false;
    g.error.clear();

    if(!load_fonts()) {
        g.error = "找不到可用的阅读字体";
        return false;
    }

    // 引擎只认 EPUB,TXT 得先包成一本最小 EPUB。中间产物和分页缓存都放在同一条
    // 缓存目录里,源文件没动过就直接白拿现成的。
    const std::string cache_dir = reader::book_cache_dir(path, g_settings.cache_dir());
    std::string engine_path = path;
    if(path_ext(path) == ".txt") {
        std::string err;
        engine_path = txt_to_epub(path, cache_dir, &err);
        if(engine_path.empty()) {
            g.error = err.empty() ? "这个 TXT 转不了" : err;
            return false;
        }
    }

    if(!g.book.open(engine_path, cache_dir)) {
        g.error = g.book.error();
        g.forget_book();
        return false;
    }
    g.source_path = path;
    // 书开了,把书里自带的字体也装上(排版和渲染都要按族分流)。
    load_embedded_fonts();
    g.language = g.book.info().language;
    g.title = g.book.info().title;
    if(g.title.empty()) g.title = path_basename(path);
    g.author = g.book.info().author;

    const int spine_count = (int)g.book.info().spine_count;
    if(spine_count <= 0) {
        g.error = "这本书没有正文";
        g.forget_book();
        return false;
    }
    g.spine = chapter >= 0 && chapter < spine_count ? chapter : 0;
    if(!build_chapter(g.spine)) {
        g.forget_book();
        return false;
    }
    const int want = char_offset > 0 ? (int)g.page_cache.pageForChar((uint32_t)char_offset) : 0;
    g.page = want >= 0 && want < g.page_count ? want : 0;
    g.open = true;
    return true;
}

void close() {
    if(g.canvas) {
        lv_obj_delete(g.canvas);
        g.canvas = nullptr;
    }
    std::free(g.pixels);
    g.pixels = nullptr;
    g.pixel_w = g.pixel_h = g.pixel_stride = 0;
    g.forget_book();
    g.error.clear();
}

bool is_open() { return g.open; }

const std::string &path() { return g.source_path; }
const std::string &title() { return g.title; }
const std::string &author() { return g.author; }

const std::string &error() { return g.error; }

int chapter_index() { return g.spine; }
int page_index() { return g.page; }
int page_count() { return g.page_count; }

int chapter_count() { return g.open ? (int)g.book.info().spine_count : 0; }

int toc_count() { return g.open ? (int)g.book.info().toc_count : 0; }

int char_offset() {
    if(!g.open || g.page < 0) return 0;
    return (int)g.page_cache.charStart((uint32_t)g.page);
}

int percent() {
    if(!g.open || g.page_count <= 0) return 0;
    const int chapters = (int)g.book.info().spine_count;
    if(chapters <= 0) return 0;
    // 章内按页估。真按字符算要排版才知道每章多少字,翻页时等不起。
    const double fraction = (double)(g.page + 1) / (double)g.page_count;
    const double whole = ((double)g.spine + fraction) / (double)chapters;
    int pct = (int)(whole * 100.0 + 0.5);
    if(pct < 0) pct = 0;
    if(pct > 100) pct = 100;
    return pct;
}

std::vector<TocItem> toc() {
    std::vector<TocItem> out;
    if(!g.open) return out;
    for(const reader::TocRow &row : g.book.toc()) {
        TocItem item;
        item.title = row.title;
        item.chapter = row.spine_index;
        item.depth = row.depth;
        out.push_back(std::move(item));
    }
    return out;
}

int bar_height() { return bar_h(); }

void invalidate() { g.canvas_dirty = true; }

// 几何得是「这一页的」才算数 —— 翻页之后旧格子还留着,照着它选字会选到上一页的
// 位置上去。重画之前一律当没有。
static bool geometry_ready() {
    return g.open && g.geom_spine == g.spine && g.geom_page == g.page && g.box_count > 0;
}

int char_at(int x, int y) {
    if(!geometry_ready()) return -1;
    const reader::CharGeometry geom{g.boxes.data(), g.box_count, g.box_count};
    return (int)reader::canvas_char_at(geom, x, y);
}

std::vector<reader::CharRect> char_rects(int from, int to) {
    std::vector<reader::CharRect> out;
    if(!geometry_ready()) return out;
    // 一页上选中的行数撑死几十行,给 64 行,满了就少画最后几行 —— 不至于为了这个
    // 再走一次扩容。
    reader::CharRect rects[64];
    const reader::CharGeometry geom{g.boxes.data(), g.box_count, g.box_count};
    const uint32_t count = reader::canvas_char_rects(geom, (uint32_t)from, (uint32_t)to, rects, 64);
    out.assign(rects, rects + count);
    return out;
}

std::vector<Pin> page_links() {
    if(g.geom_spine != g.spine || g.geom_page != g.page) return std::vector<Pin>();
    return g.pins;
}

Note note_text(const std::string &fragment) {
    Note out;
    if(!g.open || !g.book.is_open() || fragment.empty()) return out;
    const reader::NoteBlock block = g.book.anchor_note((size_t)g.spine, fragment.c_str());
    if(!block.found) return out;
    out.found = true;
    out.marker = block.marker;
    out.body = block.body;
    out.back_fragment = block.back_fragment;
    if(!block.back_fragment.empty()) {
        uint32_t back_char = 0;
        // 回指锚点也在本章(样本里 2102 条链接全部同章),所以拿本章的锚点表解。
        if(g.page_cache.charForAnchor(freeink::book::ZipCatalog::hashPath(block.back_fragment.c_str()),
                                      &back_char)) {
            out.back_char = (int)back_char;
        }
    }
    return out;
}

int page_first_char() { return geometry_ready() ? (int)g.boxes[0].charIndex : -1; }
int page_last_char() { return geometry_ready() ? (int)g.boxes[g.box_count - 1].charIndex : -1; }

int char_line(int at, int dir) {
    if(!geometry_ready() || at < 0) return -1;
    const reader::CharGeometry geom{g.boxes.data(), g.box_count, g.box_count};
    return (int)reader::canvas_char_line(geom, (uint32_t)at, dir);
}

std::string text_range(int from, int to) {
    if(!g.open || from < 0 || to < 0) return std::string();
    g.page_mem.ensure(kPageArenaBytes);
    freeink::book::Page page{};
    if(g.page_cache.readPage((uint32_t)g.page, g.page_mem.arena, &page) !=
       freeink::book::BookStatus::Ok)
        return std::string();
    return reader::canvas_page_text(page, g.fonts.chains(), (uint32_t)from, (uint32_t)to);
}

void render(lv_obj_t *parent) {
    if(!g.open) return;

    if(g.canvas == nullptr) {
        g.pixel_w = view_w();
        g.pixel_h = view_h();
        g.pixel_stride =
            (int)lv_draw_buf_width_to_stride((uint32_t)g.pixel_w, LV_COLOR_FORMAT_ARGB8888);
        const size_t bytes = (size_t)g.pixel_stride * g.pixel_h;
        g.pixels = (uint8_t *)std::malloc(bytes);
        if(g.pixels == nullptr) {
            g.pixel_w = g.pixel_h = g.pixel_stride = 0;
            return;
        }
        g.canvas = lv_canvas_create(parent);
        lv_canvas_set_buffer(g.canvas, g.pixels, g.pixel_w, g.pixel_h,
                             LV_COLOR_FORMAT_ARGB8888);
        lv_obj_remove_flag(g.canvas, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_pos(g.canvas, 0, bar_h());
    } else {
        lv_obj_set_parent(g.canvas, parent);
    }
    // 页面永远在最底下:界面 chrome(状态栏、提示条、电源菜单)都画在它上面。
    lv_obj_move_to_index(g.canvas, 0);
    lv_obj_remove_flag(g.canvas, LV_OBJ_FLAG_HIDDEN);

    // 缓冲区里的字节是我们自己维护的,没换页就别重画 —— 而且 report_missing 会
    // 弹提示、提示又触发一次重绘,不挡住的话每帧都要重来一遍。
    if(!g.canvas_dirty) return;
    uint32_t missing = 0;
    render_current_page(&missing);
    g.canvas_dirty = false;
    report_missing(missing);
}

void set_visible(bool visible) {
    if(!g.canvas) return;
    if(visible) lv_obj_remove_flag(g.canvas, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(g.canvas, LV_OBJ_FLAG_HIDDEN);
}

bool next_page() {
    if(!g.open) return false;
    if(g.page + 1 < g.page_count) {
        ++g.page;
        g.canvas_dirty = true;
        return true;
    }
    if(!switch_chapter(g.spine + 1)) {
        ui_notice("已经是最后一页了");
        return false;
    }
    g.page = 0;
    g.canvas_dirty = true;
    return true;
}

bool prev_page() {
    if(!g.open) return false;
    if(g.page > 0) {
        --g.page;
        g.canvas_dirty = true;
        return true;
    }
    if(!switch_chapter(g.spine - 1)) {
        ui_notice("已经是第一页了");
        return false;
    }
    g.page = g.page_count - 1;
    g.canvas_dirty = true;
    return true;
}

void goto_beginning() {
    if(!g.open) return;
    if(g.spine != 0 && !switch_chapter(0)) return;
    g.page = 0;
    g.canvas_dirty = true;
}

void goto_end() {
    if(!g.open) return;
    const int last = (int)g.book.info().spine_count - 1;
    if(g.spine != last && !switch_chapter(last)) return;
    g.page = g.page_count - 1;
    g.canvas_dirty = true;
}

bool goto_chapter(int chapter) {
    if(!g.open) return false;
    if(chapter < 0 || chapter >= (int)g.book.info().spine_count) return false;
    if(chapter != g.spine && !switch_chapter(chapter)) return false;
    g.page = 0;
    g.canvas_dirty = true;
    return true;
}

bool goto_char(int chapter, int char_off) {
    if(!g.open) return false;
    if(chapter < 0 || chapter >= (int)g.book.info().spine_count) return false;
    if(chapter != g.spine && !switch_chapter(chapter)) return false;
    int page = (int)g.page_cache.pageForChar((uint32_t)(char_off > 0 ? char_off : 0));
    if(page >= g.page_count) page = g.page_count - 1;
    if(page < 0) page = 0;
    g.page = page;
    g.canvas_dirty = true;
    return true;
}

bool apply_settings() {
    if(!g.open) return false;
    // 位置得在重排之前记下来:页码是排版参数的产物,重排之后只有章内字符偏移
    // 还对得上。
    const int keep_char = char_offset();

    if(!load_fonts()) {
        g.error = "找不到可用的阅读字体";
        return false;
    }
    // load_fonts() 会把内嵌族一起清掉,重装一遍。
    load_embedded_fonts();
    const uint32_t generation =
        freeink::book::layoutGenerationHash(make_params(), g.fonts.fingerprint());
    if(generation == g.generation) {
        // 排版参数没动(比如只改了主题)——重画一次就行,不用白搭一遍排版。
        g.canvas_dirty = true;
        return true;
    }

    g.page_cache = freeink::book::PageCacheReader{};
    if(!build_chapter(g.spine)) return false;

    int page = (int)g.page_cache.pageForChar((uint32_t)keep_char);
    if(page >= g.page_count) page = g.page_count - 1;
    if(page < 0) page = 0;
    g.page = page;
    g.canvas_dirty = true;
    return true;
}

}  // namespace reader_page
