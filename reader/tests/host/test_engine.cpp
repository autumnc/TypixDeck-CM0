// 引擎适配层的主机测试。
//
// fixtures(几本现打的 epub)由 FreeInkBook 自带的 test/host/run.sh 生成,目录从
// argv[1] 拿 —— scripts/test-host.sh 会先跑那一步再跑这里。

#include "engine/book_engine.h"
#include "engine/free_type_font.h"
#include "engine/page_canvas.h"
#include "engine/posix_storage.h"
#include "engine/reader_font_set.h"
#include "engine/reading_font.h"
#include "file_util.h"

#include "achievements.h"
#include "annotations.h"
#include "shelf.h"
#include "settings.h"
#include "stats_store.h"
#include "txt_import.h"

#include "cache/PageCache.h"
#include "css/Css.h"
#include "layout/ChapterLayout.h"
#include "render/TtfFont.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

static int g_total = 0;
static int g_failed = 0;

#define CHECK(cond)                                                   \
    do {                                                              \
        ++g_total;                                                    \
        if(!(cond)) {                                                 \
            ++g_failed;                                               \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
        }                                                             \
    } while(0)

#define CHECK_STR(got, want)                                             \
    do {                                                                 \
        ++g_total;                                                       \
        const std::string g_ = (got);                                    \
        const std::string w_ = (want);                                   \
        if(g_ != w_) {                                                   \
            ++g_failed;                                                  \
            std::printf("FAIL %s:%d  %s\n   得到 \"%s\"\n   期望 \"%s\"\n", \
                        __FILE__, __LINE__, #got, g_.c_str(), w_.c_str()); \
        }                                                                \
    } while(0)

// 数 UTF-8 码点(和引擎的 countChars 一个算法)。
static uint32_t count_utf8(const char *text, uint32_t len) {
    uint32_t chars = 0;
    for(uint32_t i = 0; i < len; ++i)
        if(((unsigned char)text[i] & 0xC0) != 0x80) ++chars;
    return chars;
}

// 测试里只挂一条默认链:FontChainSet 没有内嵌族,所有 run 都落到它上面 —— 和
// 以前直接把 ReadingFont::chain() 递给渲染器等价。
struct TestFonts {
    reader::ReadingFont font;
    freeink::book::FontChainSet chains;

    bool load(const std::string &regular, const std::string &bold = "",
              const std::string &fallback = "") {
        if(!font.load(regular, bold, fallback)) return false;
        chains.def = &font.chain();
        return true;
    }
    bool ready() const { return font.ready(); }
    uint32_t fingerprint() const { return font.fingerprint(); }
    const std::vector<std::string> &loaded_paths() const { return font.loaded_paths(); }
};

// 字体测试用哪几支字体:环境变量优先,否则在一串常见路径里挑第一个存在的。
// 挑不到就跳过(测试不该因为机器上没装字体而红)。
static std::string pick_font(const char *env, const std::vector<std::string> &candidates) {
    const char *override_path = getenv(env);
    if(override_path && *override_path) return override_path;
    for(const std::string &path : candidates) {
        if(file_exists(path)) return path;
    }
    return "";
}

static std::string home_font(const char *name) {
    const char *home = getenv("HOME");
    return std::string(home ? home : "") + "/.fonts/" + name;
}

static void test_cache_storage(const std::string &dir) {
    reader::PosixCacheStorage cache;
    CHECK(cache.open(dir));
    CHECK(cache.is_open());
    CHECK(!cache.exists("pages.bin"));
    CHECK(cache.fileSize("pages.bin") < 0);

    // 写流:写完 endWrite 才落到目标名。
    CHECK(cache.beginWrite("pages.bin"));
    CHECK(cache.write("hello", 5));
    char buf[64] = "";
    CHECK(cache.readBackAt(0, buf, 5) == 5);  // 还在写的时候就能读回自己
    CHECK(std::memcmp(buf, "hello", 5) == 0);
    CHECK(cache.endWrite());
    CHECK(cache.fileSize("pages.bin") == 5);
    CHECK(cache.readAt("pages.bin", 1, buf, 3) == 3);
    CHECK(std::memcmp(buf, "ell", 3) == 0);
    // 偏移超过文件尾:读多少算多少,不算错误。
    CHECK(cache.readAt("pages.bin", 3, buf, 8) == 2);

    // 半路放弃的写不能碰到上一份能用的内容。
    CHECK(cache.beginWrite("pages.bin"));
    CHECK(cache.write("WORLD", 5));
    cache.close();
    CHECK(cache.open(dir));
    CHECK(cache.fileSize("pages.bin") == 5);
    CHECK(cache.readAt("pages.bin", 0, buf, 5) == 5);
    CHECK(std::memcmp(buf, "hello", 5) == 0);

    CHECK(cache.remove("pages.bin"));
    CHECK(!cache.exists("pages.bin"));

    // 名字里带路径的一律拒绝,别让引擎把我们写到目录外面。
    CHECK(!cache.beginWrite("a/b"));
    CHECK(!cache.beginWrite(".."));
    CHECK(!cache.beginWrite("../escape"));
    CHECK(!cache.exists("a/b"));
}

static void test_book_open(const std::string &fixtures) {
    const std::string minimal = fixtures + "/minimal.epub";
    const std::string cache_root = fixtures + "/engine-cache";
    const std::string cache_dir = reader::book_cache_dir(minimal, cache_root);
    CHECK(!cache_dir.empty());
    CHECK(cache_dir != reader::book_cache_dir(fixtures + "/ncxonly.epub", cache_root));

    reader::OpenBook book;
    CHECK(book.open(minimal, cache_dir));
    CHECK(book.is_open());
    CHECK(book.error().empty());

    const reader::BookInfo info = book.info();
    CHECK_STR(info.title, "The Test Book");
    CHECK_STR(info.author, "Ann Author");
    CHECK_STR(info.language, "en");
    CHECK_STR(info.identifier, "urn:uuid:freeinkbook-fixture-0001");
    CHECK(info.spine_count == 8);
    CHECK(info.toc_count == 3);

    for(size_t i = 0; i < info.spine_count; ++i) {
        std::string href;
        CHECK(book.spine_href(i, &href));
        CHECK(!href.empty());
        CHECK(href.size() > 6 && href.compare(href.size() - 6, 6, ".xhtml") == 0);
    }

    const std::vector<reader::TocRow> toc = book.toc();
    CHECK(toc.size() == 3);
    CHECK_STR(toc[0].title, "Chapter One");
    CHECK(toc[0].depth == 0);
    CHECK(toc[0].spine_index == 0);
    CHECK_STR(toc[1].title, "Section 1.1");
    CHECK(toc[1].depth == 1);
    CHECK_STR(toc[2].title, "Chapter Two");
    CHECK(toc[2].spine_index == 1);

    // 索引已经落盘了。
    CHECK(file_exists(cache_dir + "/catalog.fibc"));

    // 第二次打开走的是「读回常驻表」那条路,不是重建。把缓存目录设成不可写来区分:
    // 重建要先写 .tmp,读回不需要写。以 root 跑时权限位不起作用,那种情况下跳过。
    if(geteuid() != 0) {
        CHECK(chmod(cache_dir.c_str(), 0555) == 0);
        reader::OpenBook again;
        CHECK(again.open(minimal, cache_dir));
        CHECK_STR(again.info().title, "The Test Book");
        CHECK(chmod(cache_dir.c_str(), 0755) == 0);
    }

    // 缓存删掉后重建,结果要和第一次一致。
    remove_file_if_exists(cache_dir + "/catalog.fibc");
    reader::OpenBook rebuilt;
    CHECK(rebuilt.open(minimal, cache_dir));
    CHECK_STR(rebuilt.info().title, "The Test Book");
    CHECK(rebuilt.info().spine_count == 8);
    CHECK(rebuilt.info().toc_count == 3);
}

static void test_font_errors(const std::string &fixtures) {
    reader::FreeTypeFont missing;
    CHECK(!missing.ready());
    CHECK(!missing.init(fixtures + "/no-such-font.ttf"));
    CHECK(!missing.ready());
    CHECK(missing.path().empty());
    // 文件在但不是字体:也不能崩,只是永远不 ready。
    CHECK(!missing.init(fixtures + "/garbage.bin"));
    CHECK(!missing.ready());

    // 没字体时接口仍然得像回事:量宽给 0、行高给一个等于字号的兜底值。
    CHECK(!missing.hasGlyph('A'));
    CHECK(missing.advance('A', 32, 0) == 0);
    CHECK(missing.lineHeight(32) == 32);
    CHECK(missing.ascent(32) == 32);
    CHECK(missing.kerning('A', 'V', 32, 0) == 0);
    CHECK(missing.ligature('f', 'i', 0) == 0);
    CHECK(missing.rasterize('A', 32) == nullptr);
}

static void test_font_metrics(const std::string &latin) {
    if(latin.empty()) {
        std::printf("跳过字体度量测试:没找到可用的 ttf/otf\n");
        return;
    }

    reader::FreeTypeFont font;
    CHECK(!font.ready());
    CHECK(font.init(latin));
    CHECK(font.ready());
    CHECK_STR(font.path(), latin);
    // 同一个对象不吃第二份 face —— 调用方换字体得换对象,不然排版/渲染那份
    // 度量会悄悄错位。
    CHECK(!font.init(latin));

    // 行高必须够装下 ascent,否则第一行会被上边距切掉。
    const int16_t asc32 = font.ascent(32);
    const int16_t lh32 = font.lineHeight(32);
    CHECK(asc32 > 0);
    CHECK(lh32 >= asc32);
    CHECK(font.ascent(64) > asc32);
    CHECK(font.lineHeight(64) > lh32);

    const int16_t adv_m = font.advance('M', 32, 0);
    CHECK(adv_m > 0);
    CHECK(font.advance('M', 64, 0) > adv_m);
    CHECK(font.advance('i', 32, 0) < adv_m);  // 窄字母得比 M 窄
    // 空格没有位图但有宽度 —— 排版全靠这个。
    CHECK(font.advance(' ', 32, 0) > 0);

    // 没有的字形:量宽 0、栅格化给 nullptr。渲染侧按「空着但笔往前走 0」处理。
    const uint32_t absent = 0x10FFFD;  // 私用区最后一个码点,正常字体都不认
    CHECK(!font.hasGlyph(absent));
    CHECK(font.advance(absent, 32, 0) == 0);
    CHECK(font.rasterize(absent, 32) == nullptr);

    const freeink::book::GlyphBitmap *m = font.rasterize('M', 32);
    CHECK(m != nullptr);
    if(m != nullptr) {
        CHECK(m->width > 0 && m->height > 0);
        CHECK(m->pixels != nullptr);
        CHECK(m->yoff < 0);  // 基线以上:yoff 是负的
        CHECK(m->advance == adv_m);
        CHECK(m->height <= font.lineHeight(32));
        size_t ink = 0;
        const size_t area = static_cast<size_t>(m->width) * m->height;
        for(size_t i = 0; i < area; ++i) {
            if(m->pixels[i] != 0) ++ink;
        }
        CHECK(ink > 0);  // 位图里得真有墨,不能是一块空白
    }

    // 空格:零尺寸位图(或者干脆没像素),但不是 nullptr —— 渲染侧靠
    // 「glyph 非空但宽高为 0」跳过绘制,靠 advance 往前推。
    const freeink::book::GlyphBitmap *space = font.rasterize(' ', 32);
    CHECK(space != nullptr);
    if(space != nullptr) CHECK(space->width == 0 || space->height == 0);

    // 位图缓存的语义:再问一次 M,拿回同一份内容(指针同一、像素逐字节相同)。
    // 渲染侧拿到就画,不跨字符留着,但缓存本身不能把之前的答案改坏。
    if(m != nullptr) {
        const std::vector<uint8_t> before(
            m->pixels, m->pixels + static_cast<size_t>(m->width) * m->height);
        font.rasterize('A', 32);
        font.rasterize(0x4E2D, 32);
        font.rasterize('M', 64);
        const freeink::book::GlyphBitmap *again = font.rasterize('M', 32);
        CHECK(again == m);
        if(again != nullptr) {
            CHECK(again->width == m->width && again->height == m->height);
            CHECK(std::memcmp(before.data(), again->pixels, before.size()) == 0);
        }
    }

    // 字号不同,同一位图必须不同(缓存键得带上字号)。
    const freeink::book::GlyphBitmap *big = font.rasterize('M', 64);
    CHECK(big != nullptr);
    if(big != nullptr && m != nullptr) CHECK(big->height > m->height);
}

static void test_font_chain(const std::string &latin, const std::string &latin_bold,
                            const std::string &cjk) {
    if(latin.empty()) {
        std::printf("跳过字体链测试:没找到可用的 ttf/otf\n");
        return;
    }

    reader::FreeTypeFont regular;
    reader::FreeTypeFont bold;
    reader::FreeTypeFont fallback;
    CHECK(regular.init(latin));
    if(!latin_bold.empty()) CHECK(bold.init(latin_bold));
    if(!cjk.empty()) CHECK(fallback.init(cjk));

    freeink::book::FontChain chain;
    CHECK(chain.add(&regular, freeink::book::StyleNone));
    if(bold.ready()) CHECK(chain.add(&bold, freeink::book::StyleBold));
    if(fallback.ready() && !regular.hasGlyph(0x4E2D)) {
        CHECK(chain.add(&fallback, freeink::book::StyleNone));
    }

    CHECK(chain.fontFor('A') == &regular);
    if(bold.ready()) {
        CHECK(chain.fontFor('A', freeink::book::StyleBold) == &bold);
    }
    if(fallback.ready() && chain.covers(0x4E2D)) {
        CHECK(chain.fontFor(0x4E2D) == &fallback);
    }

    // 关键不变量:链上量出来的宽度/行高,和它选中的那支字体自己量出来的必须
    // 一模一样。排版量一遍、渲染再画一遍,两个数同源才不会错位。
    CHECK(chain.advance('A', 32, 0) == regular.advance('A', 32, 0));
    CHECK(chain.lineHeight(32) == regular.lineHeight(32));
    CHECK(chain.ascent(32) == regular.ascent(32));
    if(fallback.ready() && chain.fontFor(0x4E2D) == &fallback) {
        CHECK(chain.advance(0x4E2D, 32, 0) == fallback.advance(0x4E2D, 32, 0));
    }

    // 连字表两侧必须一致 —— 排版用它替换码点并烘进 run 文本,渲染侧不能再算
    // 一遍,所以这份表就是唯一事实。
    if(regular.hasGlyph(0xFB01)) {
        CHECK(chain.ligature('f', 'i', 0) == 0xFB01);
    }
    CHECK(chain.ligature('x', 'y', 0) == 0);

    // 跨字体的一对不该连字(宽度会算错)。
    if(chain.fontFor('f', 0) != chain.fontFor(0x4E2D, 0)) {
        CHECK(chain.kerning('f', 0x4E2D, 32, 0) == 0);
    }
}

// 画一页真实排版的正文:布局 → 落进页缓存 → 读回 → 混进 ARGB8888。这条链就是
// 设备上翻一页走的全部路径,所以这里量出来的东西和设备上该是一致的。
static void test_canvas_page(const std::string &fixtures, const std::string &latin,
                             const std::string &cjk) {
    if(latin.empty()) {
        std::printf("跳过版面渲染测试:没找到可用的 ttf/otf\n");
        return;
    }

    TestFonts fonts;
    CHECK(fonts.load(latin, "", cjk));
    CHECK(fonts.ready());
    CHECK(fonts.fingerprint() != 0);
    CHECK(!fonts.loaded_paths().empty());

    const std::string minimal = fixtures + "/minimal.epub";
    reader::OpenBook book;
    CHECK(book.open(minimal, reader::book_cache_dir(minimal, fixtures + "/engine-render")));
    if(!book.is_open()) return;

    const int kW = 1024, kH = 768, kMargin = 60;
    freeink::book::LayoutParams params;
    params.pageWidth = (int16_t)kW;
    params.pageHeight = (int16_t)kH;
    params.marginLeft = params.marginRight = (int16_t)kMargin;
    params.marginTop = params.marginBottom = (int16_t)kMargin;
    params.baseSizePx = 32;
    params.language = "en";
    params.font = &fonts.font.chain();
    params.defaultAlign = freeink::book::TextAlign::Justify;
    params.stylesheet = book.catalog().stylesheet();

    freeink::book::ZipEntry entry;
    std::string href;
    CHECK(book.catalog().spineEntry(0, &entry) == freeink::book::BookStatus::Ok);
    CHECK(book.spine_href(0, &href));

    const uint32_t generation = freeink::book::layoutGenerationHash(params, fonts.fingerprint());
    char cache_name[64] = "";
    CHECK(freeink::book::pageCacheName(0, generation, cache_name, sizeof(cache_name)));

    std::vector<uint8_t> layout_mem(1024 * 1024);
    std::vector<uint8_t> parse_mem(320 * 1024);
    std::vector<uint8_t> writer_mem(64 * 1024);
    std::vector<uint8_t> index_mem(256 * 1024);
    std::vector<uint8_t> page_mem(256 * 1024);
    freeink::book::Arena layout_arena(layout_mem.data(), layout_mem.size());
    freeink::book::Arena parse_arena(parse_mem.data(), parse_mem.size());
    freeink::book::Arena writer_arena(writer_mem.data(), writer_mem.size());
    freeink::book::Arena index_arena(index_mem.data(), index_mem.size());
    freeink::book::Arena page_arena(page_mem.data(), page_mem.size());

    freeink::book::PageCacheWriter writer;
    CHECK(writer.begin(book.cache(), cache_name, generation, writer_arena));
    uint32_t pages = 0;
    uint32_t chars = 0;
    CHECK(freeink::book::ChapterLayout::layout(book.source(), book.catalog().zip(), entry,
                                               href.c_str(), params, layout_arena, writer,
                                               &pages, &chars, &parse_arena) ==
          freeink::book::BookStatus::Ok);
    writer.setTotalChars(chars);
    CHECK(writer.finish());
    CHECK(pages > 0);
    CHECK(chars > 0);

    freeink::book::PageCacheReader cache;
    CHECK(cache.open(book.cache(), cache_name, generation, index_arena) ==
          freeink::book::BookStatus::Ok);
    CHECK(cache.pageCount() == pages);
    // 换了个字体指纹就该落空 —— 度量不同,缓存里的页不能再拿来画。
    CHECK(freeink::book::PageCacheReader{}.open(book.cache(), cache_name,
                                                generation ^ 0xDEADu, index_arena) !=
          freeink::book::BookStatus::Ok);

    const int kStride = kW * 4;
    std::vector<uint8_t> pixels((size_t)kStride * kH);
    const reader::CanvasBuffer canvas = reader::canvas_buffer(pixels.data(), kW, kH);
    reader::CanvasColors colors;
    colors.paper = 0xFFFFFF;
    colors.ink = 0x000000;

    freeink::book::Page page{};
    CHECK(cache.readPage(0, page_arena, &page) == freeink::book::BookStatus::Ok);
    CHECK(page.runCount > 0);

    // 逐字偏移。charStart/charLen 是「章节内第几个字」,和 Page::charStart 同一
    // 坐标 —— 选字、划线都靠它把像素点回文字位置,单位错了要静默错一整页。
    for(uint32_t r = 0; r + 1 < page.runCount; ++r) {
        const freeink::book::PageTextRun &a = page.runs[r];
        const freeink::book::PageTextRun &b = page.runs[r + 1];
        // 换行处不连续(行尾空白不落 run),只查同一行内相邻的两段。
        if(a.baselineY != b.baselineY) continue;
        // 只增不减,而且是「接上或跳过几个字」—— 两端对齐时词间的空格被 close()
        // 排除在分段之外(ChapterLayout.cpp:1582),成了两段之间的一个洞。洞是
        // 空白,所以很小;差成百上千就说明 charStart 的单位错了。
        CHECK(b.charStart >= a.charStart + a.charLen);
        CHECK(b.charStart - (a.charStart + a.charLen) <= 4);
    }
    for(uint32_t r = 0; r < page.runCount; ++r) {
        const freeink::book::PageTextRun &run = page.runs[r];
        CHECK(run.charStart >= page.charStart);       // run 顺序即章节顺序
        CHECK(run.charStart + run.charLen <= chars);  // 不越整章的总字数
        // 连字被烘成一个字形、软连字符被丢掉,画出来的字只会比 charLen 少。
        CHECK(count_utf8(run.text, run.len) <= (uint32_t)run.charLen);
    }

    reader::canvas_fill(canvas, colors.paper);
    uint32_t missing = 0;
    CHECK(reader::canvas_draw_page_text(page, fonts.chains, canvas, colors, &missing) == 0);
    CHECK(missing == 0);  // 英文正文配英文字体,一个字都不该缺

    // 墨迹的包围盒。左/上是排版的页边距,右/下是另一侧页边距 —— 正文跑到页边距
    // 外面就说明走笔坐标算错了。容 4 像素:斜体或某些字形会有越出笔位的侧肩。
    int min_x = kW, max_x = -1, min_y = kH, max_y = -1;
    int darkest = 255;
    size_t ink_pixels = 0;
    size_t alpha_bad = 0;
    for(int y = 0; y < kH; ++y) {
        const uint8_t *row = pixels.data() + (size_t)y * kStride;
        for(int x = 0; x < kW; ++x) {
            const uint8_t *px = row + (size_t)x * 4;
            // 纸是不透明的纯白:alpha 掉了的话 LVGL 那边会当透明处理。
            if(px[3] != 255) ++alpha_bad;
            if(px[0] == 255 && px[1] == 255 && px[2] == 255) continue;
            ++ink_pixels;
            if(x < min_x) min_x = x;
            if(x > max_x) max_x = x;
            if(y < min_y) min_y = y;
            if(y > max_y) max_y = y;
            if(px[0] < darkest) darkest = px[0];
        }
    }
    CHECK(alpha_bad == 0);
    CHECK(ink_pixels > 500);
    CHECK(min_x >= kMargin - 4);
    CHECK(max_x <= kW - kMargin + 4);
    CHECK(min_y >= kMargin - 4);
    CHECK(max_y <= kH - kMargin + 4);
    CHECK(darkest < 32);  // 覆盖率满的笔画得真有墨,不能整页都是淡灰

    // 页角还在纸色上 —— 顺带证明页边距外面没被别的什么涂过。
    CHECK(pixels[0] == 255 && pixels[1] == 255 && pixels[2] == 255);

    // 重画一遍结果逐字节一致:同样的页 + 同样的字体 → 同样的像素。翻回去看原来
    // 那一页时不该有任何抖动。
    const std::vector<uint8_t> first = pixels;
    reader::canvas_fill(canvas, colors.paper);
    CHECK(reader::canvas_draw_page_text(page, fonts.chains, canvas, colors, nullptr) == 0);
    CHECK(pixels == first);

    // 换一个「墨色和纸色都不是黑白」的主题,像素得跟着变 —— 颜色必须走参数,
    // 不能在哪层被写死。
    reader::CanvasColors sepia;
    sepia.paper = 0xF4ECD8;
    sepia.ink = 0x4A3B2A;
    reader::canvas_fill(canvas, sepia.paper);
    CHECK(reader::canvas_draw_page_text(page, fonts.chains, canvas, sepia, nullptr) == 0);
    CHECK(pixels != first);
    CHECK(pixels[0] == 0xD8 && pixels[1] == 0xEC && pixels[2] == 0xF4);  // B,G,R

    // 逐字几何 + 划线。几何是「点到的像素 → 章内第几个字」和反向的方块的依据,
    // 选字、划线全靠它;划线本身要铺在墨底下,而且得横跨两端对齐排掉的那个词间
    // 空格,不然一条划线会断在词与词之间。
    const uint32_t kMark = 0x88CCFF;  // 淡蓝,B=FF G=CC R=88
    std::vector<reader::CharBox> boxes(4096);
    reader::CharGeometry geom{boxes.data(), (uint32_t)boxes.size(), 0};

    reader::canvas_fill(canvas, colors.paper);
    reader::PageDrawOptions plain_opts;
    plain_opts.geometry = &geom;
    CHECK(reader::canvas_draw_page_text(page, fonts.chains, canvas, colors, nullptr,
                                       &plain_opts) == 0);
    // 只记几何不改画面 —— 没给划线时像素得和平时一模一样。
    CHECK(pixels == first);
    CHECK(geom.count > 0);
    CHECK(geom.count <= boxes.size());
    // 第一格就是这一页 run 表里第一个 run 的头一个字 —— 几何和排版报的是同一套
    // 章内偏移,单位错了这条立刻红。
    CHECK(boxes[0].charIndex == page.runs[0].charStart);
    // 章内偏移随落墨顺序只增不减。
    for(uint32_t b = 1; b < geom.count; ++b)
        CHECK(boxes[b].charIndex >= boxes[b - 1].charIndex);

    // 挑一条真有词间空格的行来划线。两端对齐时那条空格被 close() 排除在分段之外
    // —— 没有任何 run 画它,底色要跨过去补上,这是这套代码里最容易错的一处。标题、
    // 段末那种不拉伸的行里空格是照常画出来的,探不到,所以得挑。
    uint32_t gap = 0;
    bool have_gap = false;
    for(uint32_t b = 1; b < geom.count; ++b) {
        if(boxes[b - 1].top == boxes[b].top && boxes[b - 1].bottom == boxes[b].bottom &&
           boxes[b - 1].x2 < boxes[b].x) {
            gap = b;
            have_gap = true;
            break;
        }
    }
    CHECK(have_gap);

    const uint32_t first_line = gap > 0 ? gap : 1;
    uint32_t line_lo = first_line, line_hi = first_line;
    while(line_lo > 0 && boxes[line_lo - 1].top == boxes[first_line].top &&
          boxes[line_lo - 1].bottom == boxes[first_line].bottom)
        --line_lo;
    while(line_hi + 1 < geom.count && boxes[line_hi + 1].top == boxes[first_line].top &&
          boxes[line_hi + 1].bottom == boxes[first_line].bottom)
        ++line_hi;
    CHECK(line_hi > line_lo);

    auto pixel_at = [&](int x, int y) -> const uint8_t * {
        return pixels.data() + (size_t)y * kStride + (size_t)x * 4;
    };
    auto is_mark = [&](int x, int y) {
        if(x < 0 || y < 0 || x >= kW || y >= kH) return false;
        const uint8_t *px = pixel_at(x, y);
        return px[0] == 0xFF && px[1] == 0xCC && px[2] == 0x88;
    };

    reader::HighlightSpan span{boxes[line_lo].charIndex, boxes[line_hi].charIndex};
    reader::PageDrawOptions marked;
    marked.highlight = kMark;
    marked.spans = &span;
    marked.spanCount = 1;
    marked.geometry = &geom;
    reader::canvas_fill(canvas, colors.paper);
    CHECK(reader::canvas_draw_page_text(page, fonts.chains, canvas, colors, nullptr, &marked) == 0);
    CHECK(pixels != first);

    // 底色铺在墨底下,所以把底色设成纸色就该和没划一样 —— 反过来证明它没盖住字。
    reader::PageDrawOptions invisible = marked;
    invisible.highlight = colors.paper;
    reader::canvas_fill(canvas, colors.paper);
    CHECK(reader::canvas_draw_page_text(page, fonts.chains, canvas, colors, nullptr, &invisible) == 0);
    CHECK(pixels == first);

    // 行盒上下沿:底色正好起于 top、止于 bottom,不越到相邻行去。
    reader::canvas_fill(canvas, colors.paper);
    CHECK(reader::canvas_draw_page_text(page, fonts.chains, canvas, colors, nullptr, &marked) == 0);
    const int top = boxes[first_line].top, bottom = boxes[first_line].bottom;
    const int probe = (boxes[gap - 1].x2 + boxes[gap].x) / 2;  // 词间那个洞
    CHECK(is_mark(probe, top));       // 洞也铺到了
    CHECK(is_mark(probe, bottom - 1));
    if(top > 0) CHECK(!is_mark(probe, top - 1));      // 上不越界
    if(bottom < kH) CHECK(!is_mark(probe, bottom));   // 下不越界
    // 横向也只到选中的范围为止。
    CHECK(!is_mark(boxes[line_lo].x - 2, top));
    CHECK(!is_mark(boxes[line_hi].x2 + 1, top));
    // 别的行没被划到。
    if(line_hi + 1 < geom.count) CHECK(!is_mark(probe, boxes[line_hi + 1].top));

    // 「点到的像素 → 章内第几个字」,以及反向的「哪几个字 → 行框」。选字整条链路都
    // 压在这两个映射上,歪一点就是选中的和画出来的对不上。
    {
        reader::CharGeometry live{boxes.data(), geom.count, geom.count};

        // 每个格子正中点一下,回来的一定是它自己。零宽的格子(advance 为 0)不探 ——
        // 它和邻居共用一个点,谁赢都说得通。
        uint32_t probed = 0;
        for(uint32_t b = 0; b < geom.count && probed < 400; ++b) {
            if(boxes[b].x2 <= boxes[b].x) continue;
            ++probed;
            CHECK(reader::canvas_char_at(live, (boxes[b].x + boxes[b].x2) / 2,
                                         (boxes[b].top + boxes[b].bottom) / 2) ==
                  (int32_t)boxes[b].charIndex);
        }
        CHECK(probed > 100);

        // 一条线的首尾和它的左右空白:点在这条线上,不管 x 在哪儿都得落在这条线上。
        const int line_y = (boxes[first_line].top + boxes[first_line].bottom) / 2;
        uint32_t leftmost = line_lo, rightmost = line_lo;
        for(uint32_t b = line_lo; b <= line_hi; ++b) {
            if(boxes[b].x < boxes[leftmost].x) leftmost = b;
            if(boxes[b].x2 > boxes[rightmost].x2) rightmost = b;
        }
        CHECK(reader::canvas_char_at(live, (boxes[leftmost].x + boxes[leftmost].x2) / 2, line_y) ==
              (int32_t)boxes[leftmost].charIndex);
        CHECK(reader::canvas_char_at(live, (boxes[rightmost].x + boxes[rightmost].x2) / 2, line_y) ==
              (int32_t)boxes[rightmost].charIndex);
        // 行末右边那片空白(右边距里)、行首左边的空白:最近的还是这条线两头的字 ——
        // 点在正文外面不该跳到相邻行去。
        CHECK(reader::canvas_char_at(live, kW - 1, line_y) == (int32_t)boxes[rightmost].charIndex);
        CHECK(reader::canvas_char_at(live, 0, line_y) == (int32_t)boxes[leftmost].charIndex);
        // 正文上边的空白:最近的还是最近那一行的同一个字。
        CHECK(reader::canvas_char_at(live, (boxes[0].x + boxes[0].x2) / 2, 0) ==
              (int32_t)boxes[0].charIndex);

        // 一行选满 → 合成一个框,连词间那个洞一起盖住。
        reader::CharRect rects[256];
        const uint32_t line_rects =
            reader::canvas_char_rects(live, boxes[line_lo].charIndex, boxes[line_hi].charIndex,
                                      rects, 256);
        CHECK(line_rects == 1);
        if(line_rects == 1) {
            CHECK(rects[0].x == boxes[leftmost].x);
            CHECK(rects[0].x + rects[0].w == boxes[rightmost].x2);
            CHECK(rects[0].y == boxes[first_line].top);
            CHECK(rects[0].h == boxes[first_line].bottom - boxes[first_line].top);
            // 逐字拼的话洞里会漏 —— 这一条就是那个洞被补上的证明。
            CHECK(rects[0].x <= probe && probe < rects[0].x + rects[0].w);
        }
        // from/to 反着给是一个结果。
        CHECK(reader::canvas_char_rects(live, boxes[line_hi].charIndex, boxes[line_lo].charIndex,
                                        rects, 256) == line_rects);
        // 只选一个字就是那一格本身。
        CHECK(reader::canvas_char_rects(live, boxes[0].charIndex, boxes[0].charIndex, rects,
                                        256) == 1);
        CHECK(rects[0].x == boxes[0].x);
        CHECK(rects[0].w == boxes[0].x2 - boxes[0].x);

        // 全选 → 有多少行就有多少框,上下沿一变就断行。
        uint32_t lines = 0;
        for(uint32_t b = 0; b < geom.count; ++b)
            if(b == 0 || boxes[b].top != boxes[b - 1].top || boxes[b].bottom != boxes[b - 1].bottom)
                ++lines;
        CHECK(lines < 256);  // 一页的行数,够小才放得下
        CHECK(reader::canvas_char_rects(live, boxes[0].charIndex, boxes[geom.count - 1].charIndex,
                                        rects, 256) == lines);

        // 容量不够只写到满,不越界。
        CHECK(reader::canvas_char_rects(live, boxes[0].charIndex, boxes[geom.count - 1].charIndex,
                                        rects, 1) == 1);
        // 没几何的时候两个映射都得说「没有」,不能瞎给一个位置。
        reader::CharGeometry none{nullptr, 0, 0};
        CHECK(reader::canvas_char_at(none, 100, 100) == -1);
        CHECK(reader::canvas_char_rects(none, 0, 10, rects, 256) == 0);

        // 上下键换行。从第一行往上、最后一行往下都应该没得挪;中间的行得挪得动,
        // 而且挪过去还在纸上。
        CHECK(reader::canvas_char_line(live, boxes[0].charIndex, -1) == -1);
        CHECK(reader::canvas_char_line(live, boxes[geom.count - 1].charIndex, +1) == -1);
        CHECK(reader::canvas_char_line(live, 999999, -1) == -1);  // 不在这一页上
        uint32_t second_line = 0;
        for(uint32_t b = 0; b < geom.count; ++b) {
            if(boxes[b].top != boxes[0].top) {
                second_line = b;
                break;
            }
        }
        CHECK(second_line > 0);
        const int32_t up = reader::canvas_char_line(live, boxes[second_line].charIndex, -1);
        CHECK(up >= 0);
        bool up_on_first = false;
        for(uint32_t b = 0; b < geom.count; ++b)
            if(boxes[b].charIndex == (uint32_t)up) up_on_first = boxes[b].top == boxes[0].top;
        CHECK(up_on_first);
        // 从第一行再往下,应该回到第二行 —— 列可能对不上(字宽不一样),行必须对。
        const int32_t back = reader::canvas_char_line(live, (uint32_t)up, +1);
        CHECK(back >= 0);
        bool back_on_second = false;
        for(uint32_t b = 0; b < geom.count; ++b)
            if(boxes[b].charIndex == (uint32_t)back)
                back_on_second = boxes[b].top == boxes[second_line].top;
        CHECK(back_on_second);

        // 抄原文。snippet 要存进笔记文件给列表显示,抄错列表就是错的。
        //
        // 段内没有「洞」,所以整段抄下来必须和 run 自己的文本逐字节一样 —— 这条
        // 能把「多补了空格」「丢了字」「补错了标点」一次全兜住。
        uint32_t whole_runs = 0;
        for(uint16_t r = 0; r < page.runCount; ++r) {
            const freeink::book::PageTextRun &run = page.runs[r];
            // 连字烘成一个字形、软连字符被丢掉的那些段,charLen 和真字数对不上,
            // range 会切到隔壁去,跳过。
            if(count_utf8(run.text, run.len) != (uint32_t)run.charLen) continue;
            const std::string text = reader::canvas_page_text(
                page, fonts.chains, run.charStart, run.charStart + (uint32_t)run.charLen - 1);
            CHECK(text == std::string(run.text, run.len));
            ++whole_runs;
        }
        CHECK(whole_runs > 5);

        // 整页抄一遍:补进去的只有空格和换行,别的一个字都不该变。把分隔符全扔掉
        // 再和 run 表拼出来的原文比 —— 顺序、字数、内容三样一起验了。
        std::string all_runs;
        for(uint16_t r = 0; r < page.runCount; ++r)
            all_runs.append(page.runs[r].text, page.runs[r].len);
        const std::string page_text =
            reader::canvas_page_text(page, fonts.chains, 0, 0xFFFFFFFFu);
        std::string stripped;
        size_t separators = 0;
        for(char c : page_text) {
            if(c == ' ' || c == '\n') ++separators;
            else stripped += c;
        }
        std::string stripped_runs;
        for(char c : all_runs)
            if(c != ' ' && c != '\n') stripped_runs += c;
        CHECK(stripped == stripped_runs);
        // 两端对齐排掉的词间空格确实被补回来了(至少有一个) —— 否则抄出来的正文
        // 会粘成一坨,列表里没法看。
        CHECK(separators > 0);
        // 反着给 from/to 是一个结果。
        CHECK(reader::canvas_page_text(page, fonts.chains, 0xFFFFFFFFu, 0) == page_text);

        // 只抄一个字就是那一个字。
        const std::string one = reader::canvas_page_text(page, fonts.chains,
                                                         boxes[second_line].charIndex,
                                                         boxes[second_line].charIndex);
        CHECK(!one.empty());
        CHECK(one.find(' ') == std::string::npos);
        CHECK(one.find('\n') == std::string::npos);
        CHECK(count_utf8(one.c_str(), (uint32_t)one.size()) == 1);
        // 范围里一个字都没有就是空串,不能返回整页。
        CHECK(reader::canvas_page_text(page, fonts.chains,
                                       boxes[geom.count - 1].charIndex + 1000,
                                       boxes[geom.count - 1].charIndex + 2000)
                  .empty());
    }

    const int kNarrow = 512;
    std::vector<uint8_t> narrow_pixels((size_t)kNarrow * 4 * kH);
    const reader::CanvasBuffer narrow =
        reader::canvas_buffer(narrow_pixels.data(), kNarrow, kH);
    reader::canvas_fill(narrow, colors.paper);
    CHECK(reader::canvas_draw_page_text(page, fonts.chains, narrow, colors, nullptr) == 0);
    bool clipped_identical = true;
    for(int y = 0; y < kH && clipped_identical; ++y) {
        if(std::memcmp(narrow_pixels.data() + (size_t)y * kNarrow * 4,
                       first.data() + (size_t)y * kStride, (size_t)kNarrow * 4) != 0) {
            clipped_identical = false;
        }
    }
    CHECK(clipped_identical);

    // 页尾/页首之外是别的页 —— 有第二页的话,内容不该和第一页一样。
    if(cache.pageCount() > 1) {
        freeink::book::Page second{};
        CHECK(cache.readPage(1, page_arena, &second) == freeink::book::BookStatus::Ok);
        reader::canvas_fill(canvas, colors.paper);
        CHECK(reader::canvas_draw_page_text(second, fonts.chains, canvas, colors, nullptr) == 0);
        CHECK(pixels != first);
    }

    // 掉一张 PPM 出来给人看。CLI 上看不了图,至少能在主机上确认「这一页像不像
    // 一页书」。
    const char *out = getenv("READER_TEST_PPM");
    std::string ppm_path = out && *out ? out : "/tmp/reader-canvas-page0.ppm";
    FILE *f = std::fopen(ppm_path.c_str(), "wb");
    if(f != nullptr) {
        std::fprintf(f, "P6\n%d %d\n255\n", kW, kH);
        const std::vector<uint8_t> &src = first;
        std::vector<uint8_t> rgb((size_t)kW * 3);
        for(int y = 0; y < kH; ++y) {
            const uint8_t *row = src.data() + (size_t)y * kStride;
            for(int x = 0; x < kW; ++x) {
                rgb[(size_t)x * 3 + 0] = row[(size_t)x * 4 + 2];
                rgb[(size_t)x * 3 + 1] = row[(size_t)x * 4 + 1];
                rgb[(size_t)x * 3 + 2] = row[(size_t)x * 4 + 0];
            }
            std::fwrite(rgb.data(), 1, rgb.size(), f);
        }
        std::fclose(f);
        std::printf("  版面渲染样张: %s (%u 页, %u 字)\n", ppm_path.c_str(), pages, chars);
    }
}

// 手搓一页来单测混排/样式那几条渲染规则 —— 不用排版,也就不受字号和页宽影响。
static void test_canvas_synthetic(const std::string &cjk) {
    const int kW = 400, kH = 200, kStride = kW * 4;
    std::vector<uint8_t> pixels((size_t)kStride * kH);
    const reader::CanvasBuffer canvas = reader::canvas_buffer(pixels.data(), kW, kH);
    reader::CanvasColors colors;
    colors.paper = 0xFFFFFF;
    colors.ink = 0x000000;

    TestFonts fonts;
    const std::string regular = pick_font("READER_TEST_FONT",
                                          {"/usr/share/fonts/noto/NotoSans-Regular.ttf",
                                           "/usr/share/fonts/noto/NotoSerif-Regular.ttf",
                                           home_font("MiSansL3vert-Regular.ttf")});
    if(regular.empty()) return;
    CHECK(fonts.load(regular, "", cjk));

    const std::string text = "Hello";
    freeink::book::PageTextRun run{};
    run.text = text.c_str();
    run.len = (uint16_t)text.size();
    run.x = 40;
    run.baselineY = 100;
    run.sizePx = 32;
    run.styleFlags = freeink::book::StyleNone;
    freeink::book::Page page{};
    page.runs = &run;
    page.runCount = 1;

    reader::canvas_fill(canvas, colors.paper);
    uint32_t first_missing = 0;
    CHECK(reader::canvas_draw_page_text(page, fonts.chains, canvas, colors, &first_missing) == 0);
    CHECK(first_missing == 0);

    int min_x = kW, max_x = -1, min_y = kH, max_y = -1;
    for(int y = 0; y < kH; ++y) {
        for(int x = 0; x < kW; ++x) {
            const uint8_t *px = pixels.data() + (size_t)y * kStride + (size_t)x * 4;
            if(px[0] == 255 && px[1] == 255 && px[2] == 255) continue;
            if(x < min_x) min_x = x;
            if(x > max_x) max_x = x;
            if(y < min_y) min_y = y;
            if(y > max_y) max_y = y;
        }
    }
    CHECK(max_x > min_x && max_y > min_y);
    // 起点就是 run.x,基线在 100 —— 字形落在基线之上,所以墨迹的底边必须比
    // 基线高,不能跑到下面去(H 没有下伸部)。
    CHECK(min_x >= run.x - 2);
    CHECK(max_y < run.baselineY);

    // run 之外的地方一格墨都不许有。
    CHECK(pixels[0] == 255 && pixels[(size_t)(kH - 1) * kStride + (kW - 1) * 4] == 255);

    // 加粗:同样的文本同样的起点,粗的那一版必须更黑(合成粗体是双次描边)。
    const std::vector<uint8_t> plain = pixels;
    run.styleFlags = freeink::book::StyleBold;
    reader::canvas_fill(canvas, colors.paper);
    CHECK(reader::canvas_draw_page_text(page, fonts.chains, canvas, colors, nullptr) == 0);
    size_t bold_ink = 0, plain_ink = 0;
    for(size_t i = 0; i < pixels.size(); i += 4) {
        if(pixels[i] != 255) ++bold_ink;
        if(plain[i] != 255) ++plain_ink;
    }
    CHECK(bold_ink > plain_ink);

    // 下划线:基线下面多出一条实心横线,笔位范围内的每一列都该有墨。
    run.styleFlags = freeink::book::StyleUnderline;
    reader::canvas_fill(canvas, colors.paper);
    CHECK(reader::canvas_draw_page_text(page, fonts.chains, canvas, colors, nullptr) == 0);
    const int underline_y = run.baselineY + 3;  // sizePx >= 24
    int covered = 0;
    for(int x = 0; x < kW; ++x) {
        if(pixels[(size_t)underline_y * kStride + (size_t)x * 4] == 0) ++covered;
    }
    CHECK(covered > (max_x - min_x));
    // 线是连续的一段,不是散点。
    int longest = 0, current = 0;
    for(int x = 0; x < kW; ++x) {
        if(pixels[(size_t)underline_y * kStride + (size_t)x * 4] == 0) {
            if(++current > longest) longest = current;
        } else {
            current = 0;
        }
    }
    CHECK(longest == covered);

    // 画布比 run 矮:上半截该留墨,底下越界的部分丢掉 —— 越过缓冲区边界写会
    // 直接踩坏堆。
    std::vector<uint8_t> tiny((size_t)kW * 4 * 8);
    const reader::CanvasBuffer small = reader::canvas_buffer(tiny.data(), kW, 8);
    reader::canvas_fill(small, colors.paper);
    run.styleFlags = freeink::book::StyleBold | freeink::book::StyleUnderline;
    reader::canvas_draw_page_text(page, fonts.chains, small, colors, nullptr);

    // 整条 run 在左边外面:一格墨都不该落在画布上,而且不能越界写。
    run.x = -1000;
    reader::canvas_draw_page_text(page, fonts.chains, small, colors, nullptr);
    bool untouched = true;
    for(int i = 0; i < kW * 8; ++i) {
        if(tiny[(size_t)i * 4] != 255) {
            untouched = false;
            break;
        }
    }
    CHECK(untouched);
}

static bool write_text(const std::string &path, const std::string &content) {
    FILE *f = fopen(path.c_str(), "wb");
    if(!f) return false;
    const bool ok = fwrite(content.data(), 1, content.size(), f) == content.size();
    fclose(f);
    return ok;
}

static void clear_dir(const std::string &dir) {
    for(const DirEntry &e : list_dir(dir))
        if(!e.is_dir) remove_file_if_exists(path_join(dir, e.name));
}

static void test_shelf(const std::string &fixtures) {
    const std::string home = fixtures + "/shelf-home";
    const std::string lib = home + "/lib";
    CHECK(ensure_dir_path(lib + "/subdir"));
    setenv("HOME", home.c_str(), 1);
    const std::string data_dir = g_settings.data_dir();
    CHECK(ensure_dir_path(data_dir + "/bookmarks"));
    remove_file_if_exists(g_settings.recent_books_path());
    clear_dir(data_dir + "/bookmarks");

    CHECK(!shelf::is_book("x.pdf"));
    CHECK(!shelf::is_book("x"));
    CHECK(shelf::is_book("x.epub"));
    CHECK(shelf::is_book("x.EPUB"));
    CHECK(shelf::is_book("x.txt"));

    CHECK(write_text(lib + "/b.epub", "b"));
    CHECK(write_text(lib + "/A.txt", "a"));
    CHECK(write_text(lib + "/notes.pdf", "not a book"));
    CHECK(write_text(lib + "/.hidden.epub", "hidden"));

    // 子目录在前,书按名字不分大小写排;非书、隐藏文件都不列。
    const std::vector<shelf::Entry> entries = shelf::list(lib);
    CHECK(entries.size() == 3);
    CHECK(entries[0].is_dir);
    CHECK_STR(entries[0].name, "subdir");
    CHECK_STR(entries[1].name, "A.txt");
    CHECK_STR(entries[2].name, "b.epub");
    CHECK(entries[2].size == 1);

    // 目录读不出来给空表,不该崩。
    CHECK(shelf::list(lib + "/no-such-dir").empty());

    // 最近在读:新的在最前,同一本再记一次只是提前并更新位置。
    CHECK(shelf::recents().empty());
    shelf::touch(lib + "/A.txt", "甲", 3, 120);
    shelf::touch(lib + "/b.epub", "乙", 0, 0);
    std::vector<shelf::Recent> recents = shelf::recents();
    CHECK(recents.size() == 2);
    CHECK_STR(recents[0].path, lib + "/b.epub");
    CHECK_STR(recents[1].title, "甲");

    shelf::touch(lib + "/A.txt", "甲", 7, 900);
    recents = shelf::recents();
    CHECK(recents.size() == 2);
    CHECK_STR(recents[0].path, lib + "/A.txt");
    CHECK(recents[0].chapter == 7);
    CHECK(recents[0].char_offset == 900);
    CHECK(recents[0].opened > 0);

    // 标题里的 TAB/换行会把记录切歪,落盘前该被换成空格。
    shelf::touch(lib + "/b.epub", "带\t制表\n和换行", 1, 2);
    recents = shelf::recents();
    CHECK_STR(recents[0].title, "带 制表 和换行");

    // 已经不存在的文件不该停留在列表里。
    remove_file_if_exists(lib + "/b.epub");
    recents = shelf::recents();
    CHECK(recents.size() == 1);
    CHECK_STR(recents[0].path, lib + "/A.txt");
    shelf::forget(lib + "/A.txt");
    CHECK(shelf::recents().empty());

    // 书签:按书分文件,同一页再记一次只更新标签。
    CHECK(shelf::bookmarks(lib + "/A.txt").empty());
    const int first = shelf::add_bookmark(lib + "/A.txt", 2, 480, "第 3 章 · 第 2 页");
    CHECK(first == 0);
    CHECK(shelf::add_bookmark(lib + "/A.txt", 5, 10, "第 6 章 · 第 1 页") == 1);
    CHECK(shelf::add_bookmark(lib + "/A.txt", 2, 480, "换个名字") == 0);
    std::vector<shelf::Bookmark> marks = shelf::bookmarks(lib + "/A.txt");
    CHECK(marks.size() == 2);
    CHECK_STR(marks[0].label, "换个名字");
    CHECK(marks[0].chapter == 2);
    CHECK(marks[0].char_offset == 480);
    CHECK(marks[0].at > 0);
    CHECK_STR(marks[1].label, "第 6 章 · 第 1 页");

    // 书签是按书分的 —— 换一本不该看见另一本的书签。
    CHECK(shelf::bookmarks(lib + "/A.txt" + "-另一个文件").empty());

    CHECK(shelf::remove_bookmark(lib + "/A.txt", 0));
    marks = shelf::bookmarks(lib + "/A.txt");
    CHECK(marks.size() == 1);
    CHECK(marks[0].chapter == 5);
    CHECK(!shelf::remove_bookmark(lib + "/A.txt", 9));
    CHECK(shelf::remove_bookmark(lib + "/A.txt", 0));
    // 空了就该把文件删掉,不留一个空壳。
    CHECK(shelf::bookmarks(lib + "/A.txt").empty());
}

static void test_annotations(const std::string &fixtures) {
    const std::string home = fixtures + "/annot-home";
    const std::string lib = home + "/lib";
    CHECK(ensure_dir_path(lib));
    setenv("HOME", home.c_str(), 1);
    CHECK(ensure_dir_path(g_settings.annotations_dir()));
    clear_dir(g_settings.annotations_dir());

    const std::string book = lib + "/A.epub";
    CHECK(write_text(book, "x"));

    CHECK(annotations::list(book).empty());

    // 只划线不写笔记也是常事 —— 笔记空着照样得存进去。
    const int first = annotations::add(book, 2, 480, 12, "山有小口，仿佛若有光", "");
    CHECK(first == 0);
    CHECK(annotations::add(book, 5, 10, 4, "便舍船，从口入", "这一句好") == 1);

    std::vector<annotations::Mark> marks = annotations::list(book);
    CHECK(marks.size() == 2);
    CHECK(marks[0].chapter == 2);
    CHECK(marks[0].char_start == 480);
    CHECK(marks[0].char_len == 12);
    CHECK(marks[0].at > 0);
    CHECK_STR(marks[0].snippet, "山有小口，仿佛若有光");
    CHECK(marks[0].note.empty());
    CHECK_STR(marks[1].note, "这一句好");

    // 同一段再记一次是「改这一条」,不是又添一条;笔记能补上。
    CHECK(annotations::add(book, 2, 480, 14, "山有小口，仿佛若有光。", "豁然开朗") == 0);
    marks = annotations::list(book);
    CHECK(marks.size() == 2);
    CHECK(marks[0].char_len == 14);
    CHECK_STR(marks[0].note, "豁然开朗");
    CHECK_STR(marks[0].snippet, "山有小口，仿佛若有光。");

    CHECK(annotations::set_note(book, 1, "改了"));
    CHECK_STR(annotations::list(book)[1].note, "改了");
    CHECK(!annotations::set_note(book, 9, "越界"));

    // 笔记里的 TAB/换行会把记录切歪,落盘前该被换成空格,位置字段不受影响。
    CHECK(annotations::set_note(book, 0, "带\t制表\n和换行"));
    marks = annotations::list(book);
    CHECK_STR(marks[0].note, "带 制表 和换行");
    CHECK(marks[0].chapter == 2);
    CHECK(marks[0].char_start == 480);

    // 按书分文件 —— 换一本不该看见另一本的划线。
    CHECK(annotations::list(lib + "/B.epub").empty());

    CHECK(annotations::remove(book, 0));
    marks = annotations::list(book);
    CHECK(marks.size() == 1);
    CHECK(marks[0].chapter == 5);
    CHECK(!annotations::remove(book, 9));
    CHECK(annotations::remove(book, 0));
    // 空了就把文件删掉,不留一个空壳。
    CHECK(annotations::list(book).empty());
}

// 日历小工具。这几个全是纯函数,和时钟无关,可以断死值。
static void test_stats_time() {
    CHECK(stats::ordinal_for_date(1970, 1, 1) == 0);
    CHECK(stats::ordinal_for_date(2024, 1, 1) == 19723);
    CHECK(stats::weekday_from_ordinal(0) == 3);  // 1970-01-01 是周四
    // 2026-09-25 是周五。
    CHECK(stats::weekday_from_ordinal(stats::ordinal_for_date(2026, 9, 25)) == 4);

    int y = 0;
    unsigned m = 0, d = 0;
    stats::date_from_ordinal(19723, y, m, d);
    CHECK(y == 2024);
    CHECK(m == 1);
    CHECK(d == 1);
    stats::date_from_ordinal(stats::ordinal_for_date(2026, 12, 31), y, m, d);
    CHECK(y == 2026);
    CHECK(m == 12);
    CHECK(d == 31);
    // 闰年那天的前一天,跨月跨年的边界。
    stats::date_from_ordinal(stats::ordinal_for_date(2024, 3, 1) - 1, y, m, d);
    CHECK(y == 2024);
    CHECK(m == 2);
    CHECK(d == 29);

    CHECK(stats::days_in_month(2024, 2) == 29);
    CHECK(stats::days_in_month(2023, 2) == 28);
    CHECK(stats::days_in_month(1900, 2) == 28);  // 百年不闰
    CHECK(stats::days_in_month(2000, 2) == 29);  // 四百年又闰
    CHECK(stats::days_in_month(2026, 9) == 30);
    CHECK(stats::days_in_month(2026, 13) == 0);
    CHECK(stats::ordinal_for_date(2024, 13, 1) == 0);
    CHECK(stats::ordinal_for_date(2024, 2, 30) == 0);

    // 时钟准不准的分界点。这个门限挡的是「设备刚上电、时间还没同步」那种情况。
    CHECK(!stats::clock_valid(0));
    CHECK(!stats::clock_valid(1));
    CHECK(!stats::clock_valid(stats::kClockValidFrom - 1));
    CHECK(stats::clock_valid(stats::kClockValidFrom));
}

// 统计的存取。这里没法真等三分钟去验「不满 3 分钟的会话不计次」—— 只验那一段
// 不崩、快照该有的东西都在;计次那条路走的是 record_session 的手工快照。
static void test_stats_store(const std::string &fixtures) {
    const std::string home = fixtures + "/stats-home";
    CHECK(ensure_dir_path(home + "/bookmarks"));
    setenv("HOME", home.c_str(), 1);
    CHECK(ensure_dir_path(g_settings.data_dir()));

    const uint32_t today = stats::today_ordinal();
    CHECK(today != 0);  // 时钟没对上就测不了下面这些

    const std::string book_a = home + "/a.epub";
    const std::string book_b = home + "/b.epub";
    // 手工写一份和程序落盘格式一样的文件。顺序要紧:只要这一进程还没碰过统计,
    // 下面第一次读就是真的从盘上解析,顺便把格式验了。
    std::string text = "v1\n";
    text += "lastclock 1704100000\n";
    text += "session " + std::to_string(today - 1) + " 600000\n";
    text += "book " + std::to_string(90 * 60000ull) +
            " 3 600000 1704000000 1704100000 0 40 50 1\t" + book_a + "\t甲书\t作者甲\n";
    text += "bday " + std::to_string(today - 1) + " " + std::to_string(60 * 60000ull) + "\n";
    text += "bday " + std::to_string(today) + " " + std::to_string(30 * 60000ull) + "\n";
    text += "book 0 0 0 0 0 0 0 0 0\t" + book_b + "\t乙书\t\n";
    CHECK(safe_write_file(g_settings.stats_path(), text));

    const std::vector<stats::BookStat> &books = stats::books();
    CHECK(books.size() == 2);
    CHECK_STR(books[0].path, book_a);
    CHECK_STR(books[0].title, "甲书");
    CHECK_STR(books[0].author, "作者甲");
    CHECK(books[0].total_ms == 90 * 60000ull);
    CHECK(books[0].sessions == 3);
    CHECK(books[0].last_session_ms == 600000);
    CHECK(books[0].completed);
    CHECK(books[0].last_pct == 40);
    CHECK(books[0].chapter_pct == 50);
    CHECK(books[0].days.size() == 2);
    CHECK_STR(books[1].path, book_b);
    CHECK(books[1].days.empty());
    CHECK(!books[1].completed);

    CHECK(stats::books_started() == 2);
    CHECK(stats::books_finished() == 1);
    CHECK(stats::total_ms() == 90 * 60000ull);
    CHECK(stats::today_ms() == 30 * 60000ull);
    CHECK(stats::recent_ms(7) == 90 * 60000ull);
    CHECK(stats::session_log().size() == 1);
    CHECK(stats::find_book(book_a) != nullptr);
    CHECK(stats::find_book(home + "/no-such.epub") == nullptr);
    CHECK(stats::find_day(stats::reading_days(), today) != nullptr);
    CHECK(stats::find_day(stats::reading_days(), 0) == nullptr);

    // 时钟准了之后,「今天」就是真的今天,值得记一条 —— 这条也顺手验了日期偏移。
    const uint32_t epoch_now = (uint32_t)time(nullptr);
    CHECK(stats::day_ordinal(epoch_now) == today);

    // 一次真实的会话:时长是零(测试跑得比心跳快),所以不该计次。
    stats::begin_session(book_b, "乙书", "", 20);
    CHECK(stats::in_session());
    stats::update_progress(60, false);
    stats::end_session();
    CHECK(!stats::in_session());
    const stats::SessionSnapshot &snap = stats::last_session();
    CHECK(snap.valid);
    CHECK(snap.serial != 0);
    CHECK(!snap.counted);
    CHECK_STR(snap.path, book_b);
    CHECK(snap.start_pct == 0);  // 乙书之前没读过
    CHECK(snap.end_pct == 60);

    // 按天调时长:加、减、减到 0 那天就消失、减过头要拒绝。
    CHECK(stats::adjust_book_time(book_b, today, 40 * 60000));
    const stats::BookStat *b = stats::find_book(book_b);
    CHECK(b != nullptr);
    CHECK(b->total_ms == 40 * 60000ull);
    CHECK(b->days.size() == 1);
    CHECK(stats::today_ms() == 30 * 60000ull + 40 * 60000ull);
    CHECK(!stats::adjust_book_time(book_b, today, -41 * 60000));
    CHECK(stats::adjust_book_time(book_b, today, -10 * 60000));
    CHECK(stats::today_ms() == 60 * 60000ull);
    CHECK(stats::adjust_book_time(book_b, today, -30 * 60000));
    CHECK(stats::find_book(book_b)->days.empty());
    CHECK(stats::today_ms() == 30 * 60000ull);  // 甲书那半小时还在
    CHECK(!stats::adjust_book_time(book_b, 0, 60000));
    CHECK(!stats::adjust_book_time(home + "/no-such.epub", today, 60000));

    // 书被移掉,它名下的时长要跟着从合并视图里退干净。
    CHECK(stats::remove_book(book_a));
    CHECK(stats::find_book(book_a) == nullptr);
    CHECK(!stats::remove_book(book_a));
    CHECK(stats::books_started() == 1);
    CHECK(stats::total_ms() == 0);
    CHECK(stats::today_ms() == 0);
    CHECK(stats::books_finished() == 0);
    const std::string saved = read_whole_file(g_settings.stats_path());
    CHECK(saved.compare(0, 3, "v1\n") == 0);
    CHECK(saved.find("book ") != std::string::npos);
    CHECK(saved.find("bday ") == std::string::npos);  // 清零的那天不该留着

    // 达标日与连续:连着三天灌够时长,连续就是 3。
    const uint64_t enough = (uint64_t)stats::goal_minutes() * 60000ull;
    CHECK(stats::goal_minutes() >= 5);
    for(uint32_t back = 0; back < 3; ++back)
        CHECK(stats::adjust_book_time(book_b, today - back, (int64_t)enough));
    CHECK(stats::goal_days() == 3);
    CHECK(stats::current_streak_days() == 3);
    CHECK(stats::max_streak_days() == 3);
    CHECK(stats::recent_ms(7) == enough * 3);
    // 十天前再补一天:那是另一段,最长连续还是 3。
    CHECK(stats::adjust_book_time(book_b, today - 10, (int64_t)enough));
    CHECK(stats::goal_days() == 4);
    CHECK(stats::current_streak_days() == 3);
    CHECK(stats::max_streak_days() == 3);

    // 书改了名,历史要跟到新路径上 —— 不跟的话改名之后这本书在统计里就成了「没读
    // 过」,而旧路径那条永远点不开。
    const std::string book_b2 = home + "/b-改了名.epub";
    CHECK(stats::rename_book(book_b, book_b2));
    CHECK(stats::find_book(book_b) == nullptr);
    CHECK(stats::find_book(book_b2) != nullptr);
    CHECK(stats::find_book(book_b2)->total_ms == enough * 4);
    CHECK(stats::books_started() == 1);
    CHECK(!stats::rename_book(book_b, book_b2));  // 旧路径那条已经没了
    CHECK(!stats::rename_book(book_b2, book_b2)); // 路径没变不算动过
    CHECK(!stats::rename_book(book_b2, ""));

    stats::reset();
    CHECK(stats::books().empty());
    CHECK(stats::reading_days().empty());
    CHECK(stats::session_log().empty());
    CHECK(stats::total_ms() == 0);
    CHECK(stats::today_ms() == 0);
    CHECK(stats::current_streak_days() == 0);
    CHECK(!stats::in_session());
}

// 改名:文件换了名字,跟着路径走的那些旁挂数据(书签、划线、最近在读的位置)也得
// 认到新路径上 —— 不然改一次名等于把攒下的全丢了。
static void test_rename(const std::string &fixtures) {
    const std::string home = fixtures + "/rename-home";
    const std::string lib = home + "/lib";
    CHECK(ensure_dir_path(lib + "/子目录"));
    CHECK(ensure_dir_path(home + "/bookmarks"));
    setenv("HOME", home.c_str(), 1);
    CHECK(ensure_dir_path(g_settings.bookmarks_dir()));
    CHECK(ensure_dir_path(g_settings.annotations_dir()));
    clear_dir(g_settings.bookmarks_dir());
    clear_dir(g_settings.annotations_dir());
    remove_file_if_exists(g_settings.recent_books_path());

    const std::string book = lib + "/老名字.epub";
    CHECK(write_text(book, "x"));
    CHECK(shelf::add_bookmark(book, 2, 480, "第 3 章 · 第 2 页") == 0);
    CHECK(annotations::add(book, 2, 480, 4, "山有小口", "记一句") == 0);
    shelf::touch(book, "老名字", 3, 120);

    // 名字里带斜杠是想挪位置,不是改名;空名和「..」也不行。
    CHECK(shelf::rename_entry(book, "a/b") == shelf::RenameResult::InvalidName);
    CHECK(shelf::rename_entry(book, "") == shelf::RenameResult::InvalidName);
    CHECK(shelf::rename_entry(book, "..") == shelf::RenameResult::InvalidName);
    CHECK(file_exists(book));

    // 目标位置已经有东西了就不动 —— rename(2) 是直接盖掉的。
    const std::string taken = lib + "/新名字.epub";
    CHECK(write_text(taken, "y"));
    CHECK(shelf::rename_entry(book, "新名字.epub") == shelf::RenameResult::Exists);
    CHECK(file_exists(book));
    CHECK_STR(read_whole_file(taken), "y");

    // 列表是旧的、书已经被人删了的情况。
    CHECK(shelf::rename_entry(book + "-不在了", "别的") == shelf::RenameResult::Missing);

    CHECK(remove_file_if_exists(taken));
    CHECK(shelf::rename_entry(book, "新名字.epub") == shelf::RenameResult::Ok);
    CHECK(!file_exists(book));
    CHECK(file_exists(taken));

    // 书签、划线、最近在读的位置三样都跟过来了,旧路径底下不留东西。
    CHECK(shelf::bookmarks(taken).size() == 1);
    CHECK_STR(shelf::bookmarks(taken)[0].label, "第 3 章 · 第 2 页");
    CHECK(shelf::bookmarks(book).empty());
    CHECK(annotations::list(taken).size() == 1);
    CHECK_STR(annotations::list(taken)[0].note, "记一句");
    CHECK(annotations::list(book).empty());
    bool found = false;
    for(const shelf::Recent &r : shelf::recents()) {
        if(r.path != taken) continue;
        found = true;
        CHECK(r.chapter == 3);
        CHECK(r.char_offset == 120);
    }
    CHECK(found);

    // 名字没变算成了,但什么也不该动。
    CHECK(shelf::rename_entry(taken, "新名字.epub") == shelf::RenameResult::Ok);
    CHECK(shelf::bookmarks(taken).size() == 1);

    // 目录也能改,里面每一本书的旁挂数据跟着一起走。
    const std::string sub = lib + "/子目录";
    CHECK(write_text(sub + "/里面的书.epub", "z"));
    CHECK(shelf::add_bookmark(sub + "/里面的书.epub", 1, 10, "里") == 0);
    CHECK(shelf::rename_entry(sub, "子目录改") == shelf::RenameResult::Ok);
    const std::string moved = lib + "/子目录改/里面的书.epub";
    CHECK(file_exists(moved));
    CHECK(shelf::bookmarks(moved).size() == 1);
    CHECK_STR(shelf::bookmarks(moved)[0].label, "里");
    CHECK(shelf::bookmarks(sub + "/里面的书.epub").empty());
}

static void test_achievements(const std::string &fixtures) {
    const std::string home = fixtures + "/ach-home";
    CHECK(ensure_dir_path(home + "/bookmarks"));
    setenv("HOME", home.c_str(), 1);
    CHECK(ensure_dir_path(g_settings.data_dir()));

    stats::reset();
    achievements::reset();

    CHECK(achievements::total_count() > 0);
    CHECK(achievements::unlocked_count() == 0);
    CHECK(achievements::views().size() == (size_t)achievements::total_count());
    CHECK(!achievements::has_pending());

    // 一次读完的会话:开书 + 读完 + 20 分钟。
    const std::string book = home + "/x.epub";
    stats::SessionSnapshot s;
    s.valid = true;
    s.serial = 1;
    s.path = book;
    s.session_ms = 20 * 60000;
    s.counted = true;
    s.completed_this_session = true;
    s.end_pct = 100;
    achievements::record_session(s);
    // 翻开第一本书 / 读完第一本书 / 第一次坐下来读书 / 一口气读了 15 分钟。
    CHECK(achievements::unlocked_count() == 4);

    // 同一个序号再喂一遍:不该重复解锁,也不该把时长算两遍。
    const std::vector<achievements::View> after_first = achievements::views();
    achievements::record_session(s);
    CHECK(achievements::unlocked_count() == 4);
    const std::vector<achievements::View> after_replay = achievements::views();
    for(size_t i = 0; i < after_first.size(); ++i) {
        CHECK(after_first[i].title == after_replay[i].title);
        CHECK(after_first[i].progress == after_replay[i].progress);
    }

    // 没解锁的成就要看得见进度条走了一半,而且不许超过目标。
    bool saw_partial = false;
    for(const achievements::View &v : achievements::views()) {
        if(v.unlocked) continue;
        if(v.progress > 0 && v.progress < v.target) saw_partial = true;
        CHECK(v.progress <= v.target || v.target == 0);
    }
    CHECK(saw_partial);

    // 书签:解锁第一枚,而且不影响已经解锁的那些。
    achievements::record_bookmark();
    bool bookmark_unlocked = false;
    for(const achievements::View &v : achievements::views())
        if(v.title == "第一个书签") bookmark_unlocked = v.unlocked;
    CHECK(bookmark_unlocked);
    CHECK(achievements::unlocked_count() == 5);

    // 解锁提示排队,取一条少一条。
    CHECK(achievements::has_pending());
    const std::string msg = achievements::pop_message();
    CHECK(!msg.empty());
    CHECK(msg.find("成就解锁") != std::string::npos);
    while(achievements::has_pending()) achievements::pop_message();
    CHECK(achievements::pop_message().empty());
    CHECK(!achievements::has_pending());

    // 重来一遍:进度清零,但同一个会话序号不会再结算一次。
    achievements::reset();
    CHECK(achievements::unlocked_count() == 0);
    achievements::record_session(s);
    CHECK(achievements::unlocked_count() == 0);

    // 换一个序号就是新的一次会话。
    s.serial = 2;
    achievements::record_session(s);
    CHECK(achievements::unlocked_count() >= 1);

    // 落盘了,而且是一份能读回来的文件。
    const std::string file = read_whole_file(g_settings.achievements_path());
    CHECK(file.compare(0, 3, "v1\n") == 0);
    CHECK(file.find("progress ") != std::string::npos);
    CHECK(file.find("started ") != std::string::npos);
}

static void test_txt_import(const std::string &fixtures) {
    const std::string dir = fixtures + "/txt-import";
    CHECK(ensure_dir_path(dir));

    // 有章节标题的 UTF-8 文本:按标题切章。
    const std::string txt = dir + "/book.txt";
    CHECK(write_text(txt,
                     "第一章 起点\n\n第一段。\n第二段。\n\n"
                     "第二章 转折\n\n另一段。\n"));
    std::string err;
    const std::string epub = txt_to_epub(txt, dir, &err);
    CHECK(!epub.empty());
    CHECK(err.empty());
    CHECK(file_exists(epub));
    CHECK(epub.size() > 4 && epub.compare(epub.size() - 5, 5, ".epub") == 0);
    // 产物落在给它的目录里,不散在别处。
    CHECK(epub.compare(0, dir.size(), dir) == 0);

    // 源文件没动过就白拿现成的 —— 同一个路径,不重写。
    CHECK_STR(txt_to_epub(txt, dir, &err), epub);

    // 产物得是引擎认得的一本书。
    reader::OpenBook book;
    CHECK(book.open(epub, reader::book_cache_dir(epub, fixtures + "/txt-cache")));
    CHECK(book.is_open());
    CHECK(book.error().empty());
    const reader::BookInfo info = book.info();
    CHECK_STR(info.title, "book");
    CHECK_STR(info.language, "zh");
    CHECK(info.spine_count == 2);
    CHECK(info.toc_count == 2);

    // 没有章节标题的:自己造「第 N 节」,至少能跳章,不能一章都不给。
    const std::string flat = dir + "/flat.txt";
    CHECK(write_text(flat, "一段话。\n又一段话。\n"));
    const std::string flat_epub = txt_to_epub(flat, dir, &err);
    CHECK(!flat_epub.empty());
    reader::OpenBook flat_book;
    CHECK(flat_book.open(flat_epub, reader::book_cache_dir(flat_epub, fixtures + "/txt-cache")));
    CHECK(flat_book.info().spine_count >= 1);

    // GB18030 的老文本也得读得进来(第/一/章 的 GB2312 码位)。
    const std::string gbk = dir + "/gbk.txt";
    const char gbk_bytes[] = "\xB5\xDA\xD2\xBB\xD5\xC2 \xB2\xE2\xCA\xD4\n\n\xD5\xFD\xCE\xC4\xA1\xA3\n";
    {
        FILE *f = fopen(gbk.c_str(), "wb");
        CHECK(f != nullptr);
        if(f) {
            CHECK(fwrite(gbk_bytes, 1, sizeof(gbk_bytes) - 1, f) == sizeof(gbk_bytes) - 1);
            fclose(f);
        }
    }
    err.clear();
    const std::string gbk_epub = txt_to_epub(gbk, dir, &err);
    CHECK(!gbk_epub.empty());
    if(!gbk_epub.empty()) {
        reader::OpenBook gbk_book;
        CHECK(gbk_book.open(gbk_epub,
                            reader::book_cache_dir(gbk_epub, fixtures + "/txt-cache")));
        CHECK(gbk_book.is_open());
        CHECK(gbk_book.info().spine_count >= 1);
    }

    // 认不出来的编码要报错,不能瞎猜。
    const std::string bad = dir + "/bad.txt";
    const char bad_bytes[] = "\xff\xfe\x00\x01\x02\x03\x04\x05";
    {
        FILE *f = fopen(bad.c_str(), "wb");
        if(f) {
            fwrite(bad_bytes, 1, sizeof(bad_bytes) - 1, f);
            fclose(f);
        }
    }
    err.clear();
    CHECK(txt_to_epub(bad, dir, &err).empty());
    CHECK(!err.empty());

    // 源文件不在,老实报错。
    err.clear();
    CHECK(txt_to_epub(dir + "/no-such.txt", dir, &err).empty());
    CHECK(!err.empty());
}

// 逐 run 记下排版给出的族 id。byId[0] 是阅读字体,byId[1..] 是书里声明的族。
struct FontIdSink : freeink::book::PageSink {
    uint32_t runs = 0;
    uint32_t byId[9] = {0};
    uint32_t maxId = 0;

    bool onPage(const freeink::book::Page &page) override {
        for(uint16_t i = 0; i < page.runCount; ++i) {
            const uint8_t id = page.runs[i].fontId;
            ++runs;
            if(id < 9) ++byId[id];
            if(id > maxId) maxId = id;
        }
        return true;
    }
};

// 内嵌字体:@font-face / font-family 的解析,族 id 贯通排版与页缓存。
static void test_embedded_font_family(const std::string &fixtures, const std::string &latin) {
    // 一、CSS。族按 @font-face 首次声明的顺序编号,font-family 指到谁就是谁。
    std::vector<uint8_t> css_mem(64 * 1024);
    freeink::book::Arena css_arena(css_mem.data(), css_mem.size());
    freeink::book::CssStylesheetBuilder builder;
    CHECK(builder.begin(css_arena));

    const char *css =
        "@font-face { font-family: Body; src: url(fonts/body.ttf) format('truetype'); }\n"
        "@font-face { font-family: 'Body'; font-weight: bold;\n"
        "  src: url(fonts/body.woff2) format('woff2'), url('fonts/body-bold.ttf'); }\n"
        "body { font-family: Body, serif; }\n"
        "p.quote { font-family: 'No Such Face'; }\n";
    builder.addText(css, (uint32_t)std::strlen(css));

    // 第二条把 woff2 摆在最前面:FreeType 读不了,必须跳到后面那个 ttf。
    CHECK(builder.fontFaceCount() == 2);
    const freeink::book::CssFontFace *faces = builder.fontFaces();
    if(builder.fontFaceCount() == 2) {
        CHECK_STR(faces[0].path, "fonts/body.ttf");
        CHECK(faces[0].weightBold == 0);
        CHECK(faces[0].styleItalic == 0);
        CHECK_STR(faces[1].path, "fonts/body-bold.ttf");
        CHECK(faces[1].weightBold == 1);
        CHECK(faces[1].familyHash != 0);
        CHECK(faces[1].familyHash == faces[0].familyHash);  // 引号/大小写归一
    }

    const freeink::book::CssStylesheet sheet = builder.finish();
    // 同一个族声明两次只算一族(→ id 1);没声明过的名字一律 0。
    CHECK(sheet.familyCount == 1);
    if(sheet.familyCount == 1) {
        CHECK(freeink::book::cssFamilyIdFor(sheet, sheet.familyHashes[0]) == 1);
    }
    const freeink::book::CssDecl body = freeink::book::cascadeFor(sheet, "body", nullptr, nullptr);
    CHECK(body.familyId == 1);  // 列表取第一个名字
    // 指到没声明过的名字:规则里保留原始哈希(供别的 sheet 解析),但它自己
    // 的 familyId 是 0 —— 走阅读字体。
    CHECK(sheet.ruleFamilyHashes != nullptr);
    if(sheet.ruleFamilyHashes != nullptr && sheet.ruleCount >= 2) {
        CHECK(sheet.ruleFamilyHashes[1] != 0);
        CHECK(freeink::book::cssFamilyIdFor(sheet, sheet.ruleFamilyHashes[1]) == 0);
    }
    const freeink::book::CssDecl quote = freeink::book::cascadeFor(sheet, "p", "quote", nullptr);
    CHECK(quote.familyId == 0);  // 书没带 → 阅读字体

    // 二、拿真书排一遍,run 上的 fontId 得跟着 CSS 走。
    if(latin.empty()) {
        std::printf("跳过 fontId 版面测试:没找到可用的 ttf/otf\n");
        return;
    }
    const std::string minimal = fixtures + "/minimal.epub";
    reader::OpenBook book;
    CHECK(book.open(minimal, reader::book_cache_dir(minimal, fixtures + "/engine-fontid")));
    if(!book.is_open()) return;

    TestFonts fonts;
    CHECK(fonts.load(latin));

    freeink::book::ZipEntry entry;
    std::string href;
    CHECK(book.catalog().spineEntry(0, &entry) == freeink::book::BookStatus::Ok);
    CHECK(book.spine_href(0, &href));

    freeink::book::LayoutParams params;
    params.pageWidth = 640;
    params.pageHeight = 480;
    params.marginLeft = params.marginRight = 24;
    params.marginTop = params.marginBottom = 24;
    params.baseSizePx = 32;
    params.language = "en";
    params.font = &fonts.font.chain();

    auto run_layout = [&](const freeink::book::CssStylesheet *sheet_,
                          const freeink::book::FontChainSet *set_, freeink::book::PageSink &sink,
                          uint32_t *pages) -> bool {
        std::vector<uint8_t> layout_mem(1024 * 1024);
        std::vector<uint8_t> parse_mem(320 * 1024);
        freeink::book::Arena layout_arena(layout_mem.data(), layout_mem.size());
        freeink::book::Arena parse_arena(parse_mem.data(), parse_mem.size());
        params.stylesheet = sheet_;
        params.fonts = set_;
        return freeink::book::ChapterLayout::layout(book.source(), book.catalog().zip(), entry,
                                                    href.c_str(), params, layout_arena, sink, pages,
                                                    nullptr, &parse_arena) ==
               freeink::book::BookStatus::Ok;
    };

    // body 上挂了 font-family,整章都继承 —— 每一个 run 都该是族 1。
    FontIdSink with_sheet;
    CHECK(run_layout(&sheet, &fonts.chains, with_sheet, nullptr));
    CHECK(with_sheet.runs > 0);
    CHECK(with_sheet.byId[1] == with_sheet.runs);
    CHECK(with_sheet.maxId == 1);

    // 没给 FontChainSet 也照记族 id:路由信息是排版给出的,和渲染器手里有没有
    // 那套族链无关(旧调用方全靠这条不炸)。
    FontIdSink no_set;
    CHECK(run_layout(&sheet, nullptr, no_set, nullptr));
    CHECK(no_set.runs > 0);
    CHECK(no_set.byId[1] == no_set.runs);

    // 没样式表 → 全 0,走阅读字体。
    FontIdSink no_sheet;
    CHECK(run_layout(nullptr, &fonts.chains, no_sheet, nullptr));
    CHECK(no_sheet.runs > 0);
    CHECK(no_sheet.byId[0] == no_sheet.runs);
    CHECK(no_sheet.maxId == 0);

    // 走一遍 app 真正的字体持有者:load_default 之后、书里没有 @font-face 时
    // load_embedded 会提前返回 —— def 那时必须已经挂好,否则 forId(0) 解引用空指针
    // (2026-09-26 装机后「随便开一本书秒退」就是这个)。
    reader::ReaderFontSet set;
    CHECK(set.load_default(latin));
    CHECK(set.chains().def == &set.default_chain());
    CHECK(set.chains().count == 0);
    FontIdSink from_set;
    CHECK(run_layout(nullptr, &set.chains(), from_set, nullptr));
    CHECK(from_set.runs > 0);
    CHECK(from_set.byId[0] == from_set.runs);

    // 三、页缓存。fontId 占的是原先那个保留字节,写出去再读回来必须还是同一个
    // 数 —— 否则翻页重建页面时字形会突然换一支。
    std::vector<uint8_t> layout_mem(1024 * 1024), parse_mem(320 * 1024);
    std::vector<uint8_t> writer_mem(64 * 1024), index_mem(256 * 1024), page_mem(256 * 1024);
    freeink::book::Arena layout_arena(layout_mem.data(), layout_mem.size());
    freeink::book::Arena parse_arena(parse_mem.data(), parse_mem.size());
    freeink::book::Arena writer_arena(writer_mem.data(), writer_mem.size());
    freeink::book::Arena index_arena(index_mem.data(), index_mem.size());
    freeink::book::Arena page_arena(page_mem.data(), page_mem.size());

    params.stylesheet = &sheet;
    params.fonts = &fonts.chains;
    const uint32_t generation = freeink::book::layoutGenerationHash(params, fonts.fingerprint());
    // 书里的族表变了(换本书、改了 CSS)就得换一套缓存:generation 里混着
    // stylesheet 的 contentHash 与族数。
    freeink::book::LayoutParams plain_params = params;
    plain_params.stylesheet = nullptr;
    CHECK(freeink::book::layoutGenerationHash(plain_params, fonts.fingerprint()) != generation);

    char cache_name[64] = "";
    CHECK(freeink::book::pageCacheName(0, generation, cache_name, sizeof(cache_name)));
    freeink::book::PageCacheWriter writer;
    CHECK(writer.begin(book.cache(), cache_name, generation, writer_arena));
    uint32_t pages = 0;
    CHECK(freeink::book::ChapterLayout::layout(book.source(), book.catalog().zip(), entry,
                                               href.c_str(), params, layout_arena, writer, &pages,
                                               nullptr, &parse_arena) ==
          freeink::book::BookStatus::Ok);
    CHECK(writer.finish());
    CHECK(pages > 0);

    freeink::book::PageCacheReader cache;
    CHECK(cache.open(book.cache(), cache_name, generation, index_arena) ==
          freeink::book::BookStatus::Ok);
    freeink::book::Page page{};
    CHECK(cache.readPage(0, page_arena, &page) == freeink::book::BookStatus::Ok);
    CHECK(page.runCount > 0);
    uint32_t page_font1 = 0;
    for(uint32_t r = 0; r < page.runCount; ++r) {
        CHECK(page.runs[r].fontId <= 1);
        if(page.runs[r].fontId == 1) ++page_font1;
    }
    CHECK(page_font1 == page.runCount);
}

static void test_book_errors(const std::string &fixtures) {
    const std::string cache_root = fixtures + "/engine-cache";

    reader::OpenBook missing;
    CHECK(!missing.open(fixtures + "/no-such-book.epub", cache_root + "/missing"));
    CHECK(!missing.error().empty());
    CHECK(!missing.is_open());

    // 有 zip 结构但内容不是书,也要老实报错而不是崩掉。
    reader::OpenBook garbage;
    CHECK(!garbage.open(fixtures + "/garbage.bin", cache_root + "/garbage"));
    CHECK(!garbage.error().empty());
    CHECK(!garbage.is_open());
}

int main(int argc, char **argv) {
    if(argc < 2) {
        std::fprintf(stderr, "用法: %s <fixtures 目录>\n", argv[0]);
        return 2;
    }
    const std::string fixtures = argv[1];

    const std::string latin = pick_font(
        "READER_TEST_FONT",
        {"/usr/share/fonts/noto/NotoSans-Regular.ttf",
         "/usr/share/fonts/noto/NotoSerif-Regular.ttf", home_font("MiSansL3vert-Regular.ttf"),
         "/usr/share/fonts/TTF/JetBrainsMono-Regular.ttf"});
    const std::string latin_bold = pick_font(
        "READER_TEST_FONT_BOLD",
        {"/usr/share/fonts/noto/NotoSans-Bold.ttf", "/usr/share/fonts/noto/NotoSerif-Bold.ttf"});
    const std::string cjk = pick_font(
        "READER_TEST_FONT_CJK",
        {"/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
         "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
         home_font("MiSansL3vert-Regular.ttf")});

    test_cache_storage(fixtures + "/cache-storage");
    test_book_open(fixtures);
    test_book_errors(fixtures);
    test_shelf(fixtures);
    test_annotations(fixtures);
    test_stats_time();
    test_stats_store(fixtures);
    test_rename(fixtures);
    test_achievements(fixtures);
    test_txt_import(fixtures);
    test_font_errors(fixtures);
    test_font_metrics(latin);
    test_font_chain(latin, latin_bold, cjk);
    test_canvas_page(fixtures, latin, cjk);
    test_canvas_synthetic(cjk);
    test_embedded_font_family(fixtures, latin);

    std::printf("引擎适配层: %d 项检查, %d 项失败\n", g_total, g_failed);
    return g_failed == 0 ? 0 : 1;
}
