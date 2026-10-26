#include "cover.h"

#include "http.h"

#include <cstring>

// tjpgd 就是 LVGL 自带的那份(third_party/lvgl/src/libs/tjpgd),这里直接调它的
// 裸 API,而不是让 lv_image_set_src 走 LVGL 的解码器 —— 后者要么得有 FS 驱动,
// 要么得开 LV_USE_FS_MEMFS,而我们想要的其实是「自己解一次、自己缩放、自己拿着
// 一块 RGB888」。jd_prepare/jd_decomp 是 liblvgl 里的外部符号,别把这个目录的
// tjpgd.c 再加进本工程的源列表,会撞符号。
#include <tjpgd.h>
// PNG 走 lodepng,也是 LVGL 自带的那份,同样只用它的裸 API。得先按掉它的 C++ 包装:
// LVGL 那份 lodepng.h 把 std::vector/std::string 的重载那一段也塞进了 extern "C"
// 里,C++ 一编就是一片 "conflicting declaration of C function"。我们只用 C API。
#define LODEPNG_NO_COMPILE_CPP
#include <lodepng.h>

namespace {

// 和 Go 版 cover.go 那两个上限一致。
constexpr size_t kMaxBytes = 4u << 20;   // coverMaxBytes
constexpr int kMaxPixels = 1 << 20;      // coverMaxPixels

// Go 版固定要 144(它的面板只有 72 点,两倍够用)。这边面板是 1024×768、封面
// 框随字号走,所以按实际要画的尺寸去要 —— CDN 本来就是按 param 现缩的,要多大
// 给多大,既不会解出一张 1000×1000 的原图,也不会把缩略图拉大用。
std::string thumbnail_url(const std::string &raw, int size) {
    if(raw.empty() || raw.find("param=") != std::string::npos) return raw;
    const char *separator = raw.find('?') == std::string::npos ? "?" : "&";
    const std::string value = std::to_string(size);
    return raw + separator + "param=" + value + "y" + value;
}

// Go 的 coverCandidateURLs:先缩略图,再原图(万一 CDN 不认 param 还能兜住)。
std::vector<std::string> candidate_urls(const std::string &raw, int size) {
    const size_t begin = raw.find_first_not_of(" \t\r\n");
    if(begin == std::string::npos) return {};
    const std::string trimmed = raw.substr(begin, raw.find_last_not_of(" \t\r\n") - begin + 1);
    const std::string thumbnail = thumbnail_url(trimmed, size);
    if(thumbnail == trimmed) return {trimmed};
    return {thumbnail, trimmed};
}

// ── tjpgd 的两条回调 ─────────────────────────────────────────────────────────

// tjpgd 的两条回调共用同一个 device 指针 —— jd_prepare 会把传进去的那个 dev
// 原样存进 jd->device,之后输入回调和输出回调都从这里取上下文。所以它必须是
// 同一个结构:分开两个结构的话,输出回调会把输入上下文当成输出上下文用,
// 往解码源缓冲上算偏移,直接写飞。
struct JpegContext {
    // 输入侧
    const uint8_t *data = nullptr;
    size_t size = 0;
    size_t pos = 0;
    // 输出侧
    uint8_t *pixels = nullptr;  // width*height*3,RGB888,行间无填充
    int width = 0;
};

size_t jpeg_input(JDEC *jd, uint8_t *buff, size_t ndata) {
    JpegContext *ctx = static_cast<JpegContext *>(jd->device);
    if(buff == nullptr) {  // 跳过 ndata 字节
        ctx->pos = ctx->pos + ndata > ctx->size ? ctx->size : ctx->pos + ndata;
        return ndata;
    }
    size_t room = ctx->size - ctx->pos;
    if(ndata > room) ndata = room;
    if(ndata > 0) std::memcpy(buff, ctx->data + ctx->pos, ndata);
    ctx->pos += ndata;
    return ndata;
}

// tjpgd 一块一块地吐 MCU,这里按矩形搬进整图缓冲。
int jpeg_output(JDEC *jd, void *bitmap, JRECT *rect) {
    JpegContext *ctx = static_cast<JpegContext *>(jd->device);
    const uint8_t *src = static_cast<const uint8_t *>(bitmap);
    const int rect_w = rect->right - rect->left + 1;
    for(int y = rect->top; y <= (int)rect->bottom; y++) {
        uint8_t *dst = ctx->pixels + (static_cast<size_t>(y) * ctx->width + rect->left) * 3;
        std::memcpy(dst, src, static_cast<size_t>(rect_w) * 3);
        src += static_cast<size_t>(rect_w) * 3;
    }
    return 1;
}

// ── 中心方裁 + 缩放 ──────────────────────────────────────────────────────────

// 源缓冲的通道顺序。这个参数存在的唯一原因是两个解码器吐的字节序不一样:
// LVGL 的 LV_COLOR_FORMAT_RGB888 名字叫 RGB,内存里其实是 B,G,R(小端下的
// 0xRRGGBB 按字节读就是 B G R —— 见 lv_draw_sw_blend_to_rgb565.c 里
// rgb888_image_blend 取 src[2] 当红、src[0] 当蓝)。tjpgd 恰好就按 B,G,R 写,
// 原样搬即可;lodepng 给的是真正的 R,G,B,A,得换一下。
enum class ChannelOrder { Bgr, Rgb };

// 取中心正方形,再缩到 side×side。缩放用盒式平均:缩小的时候一个输出像素对
// 应一片输入像素求平均(比最近邻干净得多),放大时那片就一个像素,退化成最近邻。
// Go 版用 xdraw.ApproxBiLinear,观感上和盒式平均是同一档。
//
// 行间填充和每像素字节数由调用方给:JPEG 那条路是紧凑的 3 字节/像素,PNG 拿到的
// lv_draw_buf_t 只有 4 字节/像素一种(见 decode_png)。输出统一是 LVGL 的
// RGB888,即内存里的 B,G,R —— 所以这里按 order 把源读成逻辑上的 r/g/b,再统一
// 按 B,G,R 写出去。
void crop_and_scale(const uint8_t *src, int sw, int sh, size_t src_stride, int src_bpp,
                    ChannelOrder order, int side, std::vector<uint8_t> &out) {
    const int r_off = order == ChannelOrder::Rgb ? 0 : 2;
    const int b_off = order == ChannelOrder::Rgb ? 2 : 0;
    const int crop = sw < sh ? sw : sh;
    const int ox = (sw - crop) / 2;
    const int oy = (sh - crop) / 2;
    out.assign(static_cast<size_t>(side) * side * 3, 0);
    for(int y = 0; y < side; y++) {
        const int sy0 = oy + static_cast<int>(static_cast<int64_t>(y) * crop / side);
        int sy1 = oy + static_cast<int>(static_cast<int64_t>(y + 1) * crop / side);
        if(sy1 <= sy0) sy1 = sy0 + 1;
        for(int x = 0; x < side; x++) {
            const int sx0 = ox + static_cast<int>(static_cast<int64_t>(x) * crop / side);
            int sx1 = ox + static_cast<int>(static_cast<int64_t>(x + 1) * crop / side);
            if(sx1 <= sx0) sx1 = sx0 + 1;
            uint32_t r = 0, g = 0, b = 0, n = 0;
            for(int sy = sy0; sy < sy1; sy++) {
                const uint8_t *row =
                    src + static_cast<size_t>(sy) * src_stride + static_cast<size_t>(sx0) * src_bpp;
                for(int sx = sx0; sx < sx1; sx++) {
                    r += row[r_off];
                    g += row[1];
                    b += row[b_off];
                    row += src_bpp;
                    n++;
                }
            }
            uint8_t *q = out.data() + (static_cast<size_t>(y) * side + x) * 3;
            q[0] = static_cast<uint8_t>(b / n);
            q[1] = static_cast<uint8_t>(g / n);
            q[2] = static_cast<uint8_t>(r / n);
        }
    }
}

// 解一张 JPEG。宽高超过 coverMaxPixels 的不要 —— 原图常常是 1000×1000 以上,
// 解出来光 RGB 就是几 MB,这块板子经不起。jd_prepare 会把尺寸读出来,正好当
// Go 版那次 image.DecodeConfig 用。
bool decode_jpeg(const std::string &data, int side, std::vector<uint8_t> &pixels) {
    JpegContext ctx;
    ctx.data = reinterpret_cast<const uint8_t *>(data.data());
    ctx.size = data.size();

    JDEC jd;
    // 4KB 工作池是 tjpgd 作者给的推荐值,LVGL 自己那份也用这个数。
    alignas(8) uint8_t pool[4096];
    JRESULT rc = jd_prepare(&jd, jpeg_input, pool, sizeof(pool), &ctx);
    if(rc != JDR_OK) return false;
    if(jd.width == 0 || jd.height == 0) return false;
    if(static_cast<int32_t>(jd.width) * jd.height > kMaxPixels) return false;

    std::vector<uint8_t> full(static_cast<size_t>(jd.width) * jd.height * 3);
    ctx.pixels = full.data();
    ctx.width = jd.width;
    // jd_prepare 已经把 device 存成 &ctx 了(两条回调共用它),这里不用再设。

    rc = jd_decomp(&jd, jpeg_output, 0);
    if(rc != JDR_OK) return false;

    crop_and_scale(full.data(), jd.width, jd.height, static_cast<size_t>(jd.width) * 3, 3,
                   ChannelOrder::Bgr, side, pixels);
    return true;
}

// 解一张 PNG。和上面那支同一个路子:先只读 IHDR 拿尺寸,过不了 coverMaxPixels
// 就直接放弃 —— 原图 640×420 那种解成 RGBA 也是 MB 级,不解比解了再扔划算。
//
// LVGL 那份 lodepng 被改过,有两处必须跟着走:
//  1. lodepng_decode* 交出来的不是裸像素,而是它自己的 lv_draw_buf_t(像素在
//     ->data),得用 lv_draw_buf_destroy 还,不能 free/lv_free。
//  2. 那个 draw_buf 一律按 4 字节/像素、stride = 4*w 建,而 postProcessScanlines
//     往里写的是「紧凑」行宽 —— 只有目标本身就是 4 字节/像素时两者才对得上。
//     所以这里要 LCT_RGBA 而不是 LCT_RGB:要 RGB 的话,colortype=2 的图会走
//     lodepng 那条「原始类型已一致、无需转换」的捷径,3 字节/像素的行被塞进
//     4 字节 stride 的缓冲里,整张图错位。这块 CDN 上的缩略图恰好就是 colortype 2。
// lodepng 原生 RGBA 的字节序是 R,G,B,A(lv_lodepng.c 里那次红蓝对调是它自己为了
// 凑 LVGL 的 ARGB8888 才做的,我们不跟着走)。
bool decode_png(const std::string &data, int side, std::vector<uint8_t> &pixels) {
    const unsigned char *in = reinterpret_cast<const unsigned char *>(data.data());

    LodePNGState state;
    lodepng_state_init(&state);
    unsigned w = 0, h = 0;
    unsigned err = lodepng_inspect(&w, &h, &state, in, data.size());
    lodepng_state_cleanup(&state);
    if(err != 0 || w == 0 || h == 0) return false;
    if(static_cast<uint64_t>(w) * h > static_cast<uint64_t>(kMaxPixels)) return false;

    // 调色板/灰度/带 alpha/16 位的输入都被这一步转成 RGBA8。
    lv_draw_buf_t *buf = nullptr;
    err = lodepng_decode32(reinterpret_cast<unsigned char **>(&buf), &w, &h, in, data.size());
    if(err != 0 || buf == nullptr) {
        if(buf != nullptr) lv_draw_buf_destroy(buf);
        return false;
    }
    crop_and_scale(buf->data, static_cast<int>(w), static_cast<int>(h), buf->header.stride, 4,
                   ChannelOrder::Rgb, side, pixels);
    lv_draw_buf_destroy(buf);
    return true;
}

// 按魔数认格式。扩展名和 Content-Type 都不可信 —— 网易 CDN 上 .jpg 的实际内容是
// PNG,而且 Content-Type 还写着 image/jpg。Go 那边 image.Decode 也是这么嗅探的,
// 只是它把 jpeg/png 两个解码器都注册了,所以这里两种都得认。
bool decode_image(const std::string &data, int side, std::vector<uint8_t> &pixels) {
    if(data.size() >= 8 && std::memcmp(data.data(), "\x89PNG\r\n\x1a\n", 8) == 0)
        return decode_png(data, side, pixels);
    if(data.size() >= 3 && static_cast<uint8_t>(data[0]) == 0xff &&
       static_cast<uint8_t>(data[1]) == 0xd8 && static_cast<uint8_t>(data[2]) == 0xff)
        return decode_jpeg(data, side, pixels);
    return false;
}

// ── 界面侧的两块图 ───────────────────────────────────────────────────────────

lv_image_dsc_t g_cover_dsc;
std::vector<uint8_t> g_cover_pixels;
int g_cover_side = 0;

lv_image_dsc_t g_placeholder_dsc;
std::vector<uint8_t> g_placeholder_pixels;
int g_placeholder_side = 0;

// 把一块 RGB888 缓冲包装成 LVGL 能直接画的 dsc。CF 用 RGB888 是刻意的:
// LVGL 的软件渲染器对「RAM 里的 VARIABLE 图」是直接把指针拿去用的
// (use_directly),不会拷一份,所以缓冲得一直活着 —— 这里几块都是常驻的成员,
// 换歌只是原地换内容。
void bind_dsc(lv_image_dsc_t &dsc, std::vector<uint8_t> &pixels, int side) {
    dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    dsc.header.cf = LV_COLOR_FORMAT_RGB888;
    dsc.header.w = side;
    dsc.header.h = side;
    dsc.header.stride = side * 3;
    dsc.data_size = static_cast<uint32_t>(pixels.size());
    dsc.data = pixels.data();
    dsc.reserved = nullptr;
}

// ── 「喜欢」那颗心 ────────────────────────────────────────────────────────────

// 界面字体不一定带 U+2665;就算带,不同字体的字形轻重、胖瘦都没法控,和旁边的
// 正文拼在一起容易一个样。所以这颗心自己画:经典隐式心形
//     (x² + y² − 1)³ − x²·y³ ≤ 0
// 每像素 4×4 超采样数覆盖率。心形在这组映射下的外接框约 2.26 × 2.26 —— 恰好
// 近似正方形,所以 size×size 的方图里填得满。RGB888 没有 alpha 通道,四个角只能
// 填成调用方给的底色(填错的话心边上会露一圈方框)。
struct HeartEntry {
    int size = 0;
    uint32_t color = 0;
    uint32_t bg = 0;
    std::vector<uint8_t> pixels;
    lv_image_dsc_t dsc;
};

// 固定两个槽轮着用 —— 界面上就「喜欢 / 没喜欢」两种颜色,来回切也不会互相踢。
// 用数组而不是 vector:外面拿到的是 &entry.dsc,vector 一扩容 dsc 的地址就变了。
HeartEntry g_hearts[2];
int g_heart_next = 0;

void build_heart(HeartEntry &e, int size, uint32_t color, uint32_t back) {
    const uint8_t cr = (color >> 16) & 0xff, cg = (color >> 8) & 0xff, cb = color & 0xff;
    const uint8_t br = (back >> 16) & 0xff, bg = (back >> 8) & 0xff, bb = back & 0xff;

    e.pixels.assign(static_cast<size_t>(size) * size * 3, 0);
    constexpr int kSub = 4;  // 每轴 4 个样本 → 每像素 16 个
    for(int y = 0; y < size; y++) {
        for(int x = 0; x < size; x++) {
            int hits = 0;
            for(int sy = 0; sy < kSub; sy++) {
                const float v = (y + (sy + 0.5f) / kSub) / size;
                const float fy = 1.27f - v * 2.29f;
                for(int sx = 0; sx < kSub; sx++) {
                    const float u = (x + (sx + 0.5f) / kSub) / size;
                    const float fx = (u - 0.5f) * 2.28f;
                    const float a = fx * fx + fy * fy - 1.0f;
                    if(a * a * a - fx * fx * fy * fy * fy <= 0) hits++;
                }
            }
            const float cov = static_cast<float>(hits) / (kSub * kSub);
            uint8_t *q = e.pixels.data() + (static_cast<size_t>(y) * size + x) * 3;
            q[0] = static_cast<uint8_t>(bb + (cb - bb) * cov);
            q[1] = static_cast<uint8_t>(bg + (cg - bg) * cov);
            q[2] = static_cast<uint8_t>(br + (cr - br) * cov);
        }
    }
    e.size = size;
    e.color = color;
    e.bg = back;
    bind_dsc(e.dsc, e.pixels, size);
}

}  // namespace

bool cover_fetch(const std::string &cover_url, int side, std::vector<uint8_t> &pixels) {
    if(side <= 0) return false;
    for(const std::string &url : candidate_urls(cover_url, side)) {
        std::string data;
        std::string error;
        if(!http_get_bytes(url, kMaxBytes, data, error)) continue;
        if(decode_image(data, side, pixels)) return true;
    }
    return false;
}

const lv_image_dsc_t *cover_placeholder(int side) {
    if(side <= 0) return nullptr;
    if(side != g_placeholder_side) {
        // Go 版 defaultSongCover 在 72×72 上画:白底,圆心 (36,36) 半径 31 的
        // 黑圆盘 —— 它把 31/22/13/5 四个同心圆全涂成同一个黑,叠下来就是个实心
        // 盘,盘里 x=55 那条竖杠也因此看不见 —— 这里照这个形状按 side 放大。
        g_placeholder_pixels.assign(static_cast<size_t>(side) * side * 3, 0xff);
        const int cx = side / 2;
        const int radius = side * 31 / 72;
        const long long r2 = static_cast<long long>(radius) * radius;
        for(int y = cx - radius; y <= cx + radius; y++) {
            if(y < 0 || y >= side) continue;
            for(int x = cx - radius; x <= cx + radius; x++) {
                if(x < 0 || x >= side) continue;
                const long long dx = x - cx;
                const long long dy = y - cx;
                if(dx * dx + dy * dy > r2) continue;
                uint8_t *q = g_placeholder_pixels.data() + (static_cast<size_t>(y) * side + x) * 3;
                q[0] = q[1] = q[2] = 0;
            }
        }
        const int bar_x = side * 55 / 72;
        for(int y = side * 10 / 72; y < side * 62 / 72; y++) {
            if(y < 0 || y >= side || bar_x < 0 || bar_x >= side) continue;
            uint8_t *q =
                g_placeholder_pixels.data() + (static_cast<size_t>(y) * side + bar_x) * 3;
            q[0] = q[1] = q[2] = 0;
        }
        bind_dsc(g_placeholder_dsc, g_placeholder_pixels, side);
        g_placeholder_side = side;
    }
    return &g_placeholder_dsc;
}

void cover_clear() {
    g_cover_pixels.clear();
    g_cover_side = 0;
}

void cover_set(std::vector<uint8_t> pixels, int side) {
    g_cover_pixels = std::move(pixels);
    g_cover_side = side;
    bind_dsc(g_cover_dsc, g_cover_pixels, side);
}

const lv_image_dsc_t *cover_current() {
    if(g_cover_side <= 0 || g_cover_pixels.empty()) return nullptr;
    return &g_cover_dsc;
}

const lv_image_dsc_t *cover_heart(int size, uint32_t color, uint32_t bg) {
    if(size <= 0) return nullptr;
    for(HeartEntry &e : g_hearts)
        if(e.size == size && e.color == color && e.bg == bg) return &e.dsc;
    HeartEntry &e = g_hearts[g_heart_next];
    g_heart_next = (g_heart_next + 1) % 2;
    build_heart(e, size, color, bg);
    return &e.dsc;
}
