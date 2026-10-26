#include "engine/free_type_font.h"

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_TRUETYPE_TABLES_H

#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace reader {

namespace {

// 进程内共用一个 FT_Library(lvgl 那份 freetype 是它自己私有的,不给外部 face
// 用)。C++11 的 magic static 保证只初始化一次。
FT_Library library() {
    static FT_Library lib = [] {
        FT_Library created = nullptr;
        if(FT_Init_FreeType(&created) != 0) return static_cast<FT_Library>(nullptr);
        return created;
    }();
    return lib;
}

int16_t clamp16(long v) {
    if(v > 32767) return 32767;
    if(v < -32768) return -32768;
    return static_cast<int16_t>(v);
}

// 26.6 定点四舍五入到整数像素。
int16_t from266(FT_Pos v) { return clamp16((static_cast<long>(v) + 32) >> 6); }

// 字形缓存上限。一个字号下的常用汉字也就几千个,撞到顶说明这页确实要这么多
// 字形,清一次重来 —— 和上游 TtfFont 撞满 arena 就 flush 是同一个策略。
constexpr size_t kMaxCachedGlyphs = 4096;
// cmap 查询结果和 advance 都很小,但一本生僻字极多的书也可能把表撑大,给个上限
// 之后只算不存(结果照旧正确)。
constexpr size_t kMaxCachedMetrics = 65536;

}  // namespace

struct FreeTypeFont::Impl {
    FT_Face face = nullptr;
    std::string path;
    // 从内存建出来的 face:path 报个占位,真正的字节由调用方持有。
    bool memory = false;

    // 排版在 worker 线程、渲染在主线程,两边都会碰 face —— FT_Face 不是可重入的
    // (FT_Set_Pixel_Sizes 改的就是它本身),所有 FT 调用都在这个锁下面。
    mutable std::mutex mu;

    struct Metrics {
        int16_t height = 0;
        int16_t ascent = 0;
    };
    uint16_t sized_to = 0;  // face 当前 FT_Set_Pixel_Sizes 出来的尺寸
    std::unordered_map<uint16_t, Metrics> metrics;

    std::unordered_map<uint32_t, uint32_t> glyph_index;  // cp -> FT_UInt(0 = 缺字形)
    std::unordered_map<uint64_t, int16_t> advances;      // (cp<<16)|sizePx -> px

    struct Glyph {
        freeink::book::GlyphBitmap bitmap{};
        std::vector<uint8_t> pixels;
    };
    // unordered_map 是节点式的:rehash 不挪动元素,所以已经发出去的 &bitmap 和
    // pixels.data() 在下次 clear() 之前一直有效。
    std::unordered_map<uint64_t, Glyph> glyphs;

    ~Impl() {
        if(face != nullptr) FT_Done_Face(face);
    }

    // 下面几个都要求调用方已经持有 mu。

    uint32_t glyphIndexFor(uint32_t cp) {
        auto it = glyph_index.find(cp);
        if(it != glyph_index.end()) return it->second;
        const FT_UInt index = FT_Get_Char_Index(face, cp);
        if(glyph_index.size() < kMaxCachedMetrics) glyph_index.emplace(cp, index);
        return index;
    }

    bool setSize(uint16_t sizePx) {
        if(sized_to == sizePx) return true;
        if(FT_Set_Pixel_Sizes(face, 0, sizePx) != 0) return false;
        sized_to = sizePx;
        return true;
    }

    const Metrics *metricsFor(uint16_t sizePx) {
        auto it = metrics.find(sizePx);
        if(it != metrics.end()) return &it->second;
        if(!setSize(sizePx)) return nullptr;

        // 上游 TtfFont 用的是 (unitsAscent - unitsDescent + unitsLineGap) * scale,
        // FreeType 的 metrics.height 是同一个量(hhea/os2 那套),同一份字体两者
        // 差不到一个像素。
        Metrics m;
        m.height = from266(face->size->metrics.height);
        m.ascent = from266(face->size->metrics.ascender);
        if(m.height <= 0) m.height = clamp16(sizePx);  // 度量坏掉的字体给个兜底
        if(m.ascent <= 0) m.ascent = clamp16(sizePx);
        return &metrics.emplace(sizePx, m).first->second;
    }

    int16_t advanceFor(uint32_t cp, uint16_t sizePx) {
        const uint64_t key = (static_cast<uint64_t>(cp) << 16) | sizePx;
        auto it = advances.find(key);
        if(it != advances.end()) return it->second;

        int16_t value = 0;
        const uint32_t index = glyphIndexFor(cp);
        // FT_LOAD_DEFAULT 和 FT_LOAD_RENDER 走同一条度量路径,量出来的
        // horiAdvance 正是画的时候用的那个。空格之类没有位图的字形也有 advance。
        if(index != 0 && setSize(sizePx) &&
           FT_Load_Glyph(face, index, FT_LOAD_DEFAULT) == 0) {
            value = from266(face->glyph->advance.x);
        }
        if(advances.size() < kMaxCachedMetrics) advances.emplace(key, value);
        return value;
    }
};

FreeTypeFont::FreeTypeFont() : impl_(new Impl()) {}

FreeTypeFont::~FreeTypeFont() = default;

bool FreeTypeFont::init(const std::string &path, int face_index) {
    if(impl_->face != nullptr) return false;
    FT_Library lib = library();
    if(lib == nullptr) return false;
    // FT_New_Face 会把整份文件读进内存(十几 MB 的中文字体也就十几 MB,设备上
    // 有几百 MB 可用)。要再省得上 FT_Open_Stream 自己接 pread,先不做。
    if(FT_New_Face(lib, path.c_str(), face_index, &impl_->face) != 0) {
        impl_->face = nullptr;
        return false;
    }
    // 非矢量字体(纯点阵 ttf)拿不到干净的度量,排版会散架,直接不当它是阅读字体。
    if(!FT_IS_SCALABLE(impl_->face)) {
        FT_Done_Face(impl_->face);
        impl_->face = nullptr;
        return false;
    }
    impl_->path = path;
    return true;
}

bool FreeTypeFont::initMemory(const uint8_t *data, size_t len, int face_index) {
    if(impl_->face != nullptr) return false;
    if(data == nullptr || len == 0) return false;
    FT_Library lib = library();
    if(lib == nullptr) return false;
    // FT_New_Memory_Face 不复制这份字节 —— 它一直借到 FT_Done_Face 为止。
    if(FT_New_Memory_Face(lib, data, static_cast<FT_Long>(len), face_index, &impl_->face) != 0) {
        impl_->face = nullptr;
        return false;
    }
    if(!FT_IS_SCALABLE(impl_->face)) {
        FT_Done_Face(impl_->face);
        impl_->face = nullptr;
        return false;
    }
    impl_->memory = true;
    impl_->path = "(embedded)";
    return true;
}

bool FreeTypeFont::ready() const { return impl_->face != nullptr; }

const std::string &FreeTypeFont::path() const { return impl_->path; }

bool FreeTypeFont::bold() const {
    if(impl_->face == nullptr) return false;
    if((impl_->face->style_flags & FT_STYLE_FLAG_BOLD) != 0) return true;
    // 光靠 style_flags 会漏:不少字体根本不设 fsSelection / macStyle 的 bold 位,
    // 只用 OS/2 的 usWeightClass 说重量 —— 设备的 Go-Lava-NF-B.ttf 就是这样
    // (fsSelection 0x0100、macStyle 0),只看 style_flags 会当它是常规体。
    // 600 = SemiBold,往上一律算粗。
    const TT_OS2 *os2 =
        static_cast<const TT_OS2 *>(FT_Get_Sfnt_Table(impl_->face, ft_sfnt_os2));
    return os2 != nullptr && os2->usWeightClass >= 600;
}

bool FreeTypeFont::hasGlyph(uint32_t codepoint) const {
    if(impl_->face == nullptr) return false;
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->glyphIndexFor(codepoint) != 0;
}

int16_t FreeTypeFont::advance(uint32_t codepoint, uint16_t sizePx, uint8_t styleFlags) {
    (void)styleFlags;  // 粗体由 FontChain 路由到真正的粗体 face,这里不合成
    if(impl_->face == nullptr) return 0;
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->advanceFor(codepoint, sizePx);
}

int16_t FreeTypeFont::lineHeight(uint16_t sizePx) {
    if(impl_->face == nullptr) return clamp16(sizePx);
    std::lock_guard<std::mutex> lock(impl_->mu);
    const Impl::Metrics *m = impl_->metricsFor(sizePx);
    return m != nullptr ? m->height : clamp16(sizePx);
}

int16_t FreeTypeFont::ascent(uint16_t sizePx) {
    if(impl_->face == nullptr) return clamp16(sizePx);
    std::lock_guard<std::mutex> lock(impl_->mu);
    const Impl::Metrics *m = impl_->metricsFor(sizePx);
    return m != nullptr ? m->ascent : clamp16(sizePx);
}

int16_t FreeTypeFont::kerning(uint32_t left, uint32_t right, uint16_t sizePx,
                              uint8_t styleFlags) {
    (void)styleFlags;
    if(impl_->face == nullptr) return 0;
    std::lock_guard<std::mutex> lock(impl_->mu);
    if(!FT_HAS_KERNING(impl_->face)) return 0;
    if(!impl_->setSize(sizePx)) return 0;
    const uint32_t l = impl_->glyphIndexFor(left);
    const uint32_t r = impl_->glyphIndexFor(right);
    if(l == 0 || r == 0) return 0;
    FT_Vector delta{};
    if(FT_Get_Kerning(impl_->face, l, r, FT_KERNING_DEFAULT, &delta) != 0) return 0;
    return from266(delta.x);
}

uint32_t FreeTypeFont::ligature(uint32_t left, uint32_t right, uint8_t styleFlags) {
    (void)styleFlags;
    if(impl_->face == nullptr) return 0;
    // 和上游 TtfFont 逐字一致。排版会把替换后的码点烘进 run 文本,渲染侧不用再
    // 管 —— 但两边必须给出同一张表,否则量出来和画出来的字符对不上。
    uint32_t lig = 0;
    if(left == 'f' && right == 'f') lig = 0xFB00;
    else if(left == 'f' && right == 'i') lig = 0xFB01;
    else if(left == 'f' && right == 'l') lig = 0xFB02;
    else if(left == 0xFB00 && right == 'i') lig = 0xFB03;
    else if(left == 0xFB00 && right == 'l') lig = 0xFB04;
    return lig != 0 && hasGlyph(lig) ? lig : 0;
}

const freeink::book::GlyphBitmap *FreeTypeFont::rasterize(uint32_t codepoint,
                                                          uint16_t sizePx) {
    Impl &impl = *impl_;
    if(impl.face == nullptr) return nullptr;
    std::lock_guard<std::mutex> lock(impl.mu);

    const uint64_t key = (static_cast<uint64_t>(codepoint) << 16) | sizePx;
    auto hit = impl.glyphs.find(key);
    if(hit != impl.glyphs.end()) return &hit->second.bitmap;

    const uint32_t index = impl.glyphIndexFor(codepoint);
    if(index == 0) return nullptr;
    if(!impl.setSize(sizePx)) return nullptr;
    // FT_LOAD_RENDER 默认就是灰度抗锯齿(FT_RENDER_MODE_NORMAL),出来的
    // bitmap.buffer 正好是 GlyphBitmap 要的 8 位覆盖率。
    if(FT_Load_Glyph(impl.face, index, FT_LOAD_DEFAULT | FT_LOAD_RENDER) != 0) return nullptr;
    const FT_GlyphSlot slot = impl.face->glyph;

    const int width = static_cast<int>(slot->bitmap.width);
    const int rows = static_cast<int>(slot->bitmap.rows);

    if(impl.glyphs.size() >= kMaxCachedGlyphs) impl.glyphs.clear();
    Impl::Glyph &glyph = impl.glyphs[key];
    glyph.pixels.assign(static_cast<size_t>(width) * rows, 0);
    if(width > 0 && rows > 0) {
        const unsigned char *src = slot->bitmap.buffer;
        if(slot->bitmap.pixel_mode == FT_PIXEL_MODE_GRAY) {
            for(int y = 0; y < rows; ++y) {
                // pitch 可以是负的(自下而上存的位图)。
                std::memcpy(&glyph.pixels[static_cast<size_t>(y) * width],
                            src + static_cast<ptrdiff_t>(y) * slot->bitmap.pitch,
                            static_cast<size_t>(width));
            }
        } else if(slot->bitmap.pixel_mode == FT_PIXEL_MODE_MONO) {
            // 少数点阵字体是 1bpp,按位展开成 0/255。
            for(int y = 0; y < rows; ++y) {
                const unsigned char *row = src + static_cast<ptrdiff_t>(y) * slot->bitmap.pitch;
                for(int x = 0; x < width; ++x) {
                    if(row[x >> 3] & (0x80 >> (x & 7))) {
                        glyph.pixels[static_cast<size_t>(y) * width + x] = 255;
                    }
                }
            }
        }
        // 彩色位图(CBDT 表情之类)按空白处理:宁可空着也不要画出一块错色。
    }

    glyph.bitmap.pixels = glyph.pixels.empty() ? nullptr : glyph.pixels.data();
    glyph.bitmap.width = static_cast<uint16_t>(width);
    glyph.bitmap.height = static_cast<uint16_t>(rows);
    glyph.bitmap.xoff = static_cast<int16_t>(slot->bitmap_left);
    glyph.bitmap.yoff = static_cast<int16_t>(-slot->bitmap_top);
    glyph.bitmap.advance = impl.advanceFor(codepoint, sizePx);
    return &glyph.bitmap;
}

}  // namespace reader
