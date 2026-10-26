#include "fm_image.h"

#include "process_utils.h"

#include <csetjmp>
#include <cstdio>
#include <cstring>

#include <gif_lib.h>
#include <jpeglib.h>
#include <png.h>

namespace {

inline uint16_t pack565(int r, int g, int b) {
    if(r < 0) r = 0; if(r > 255) r = 255;
    if(g < 0) g = 0; if(g > 255) g = 255;
    if(b < 0) b = 0; if(b > 255) b = 255;
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

// 只降不升:整幅图比目标大不到 1.5 倍就保持原样,交给 LVGL 的缩放去处理 ——
// 那种程度的缩小用盒式滤波反而糊。
int fit_factor(int w, int h, int max_w, int max_h) {
    int f = 1;
    while(w / f > max_w * 3 / 2 || h / f > max_h * 3 / 2) ++f;
    return f;
}

// 行式盒式降采样。各解码库都是「一行一行给我」的形状,所以在行进来的当口顺手
// 横向平均、纵向跳行,中间不需要一张原尺寸的缓冲 —— 大图才不会把内存吃光。
class RowBox {
public:
    RowBox(int src_w, int src_h, int f, FmImage &out) : w_(src_w), f_(f), out_(out) {
        out_.w = (src_w + f - 1) / f;
        out_.h = (src_h + f - 1) / f;
        out_.px.assign((size_t)out_.w * out_.h, 0);
    }

    // rgb 是 src_w 个像素的 RGB888。
    void push(const uint8_t *rgb) {
        if(row_ % f_ == 0) {
            uint16_t *dst = out_.px.data() + (size_t)(row_ / f_) * out_.w;
            for(int x = 0; x < out_.w; ++x) {
                int r = 0, g = 0, b = 0, n = 0;
                for(int k = 0; k < f_; ++k) {
                    int sx = x * f_ + k;
                    if(sx >= w_) break;
                    const uint8_t *p = rgb + (size_t)sx * 3;
                    r += p[0];
                    g += p[1];
                    b += p[2];
                    ++n;
                }
                dst[x] = n ? pack565(r / n, g / n, b / n) : 0;
            }
        }
        ++row_;
    }

    int src_width() const { return w_; }

private:
    int w_;
    int f_;
    int row_ = 0;
    FmImage &out_;
};

// ---------------------------------------------------------------------------
// 各格式的原生解码。都解成 RGB888 的行,再灌给 RowBox。图上的缓冲只有一行 RGB,
// 整张尺寸的缓冲只有输出那一份。
// ---------------------------------------------------------------------------

struct JpegError {
    jpeg_error_mgr mgr;
    jmp_buf jump;
};

void jpeg_error_exit(j_common_ptr cinfo) {
    JpegError *e = (JpegError *)cinfo->err;
    longjmp(e->jump, 1);
}

void jpeg_emit_message(j_common_ptr, int) {}  // 截断的 jpg 只警告不当错

bool decode_jpeg(FILE *fp, int max_w, int max_h, FmImage &out) {
    jpeg_decompress_struct cinfo {};
    JpegError jerr {};
    cinfo.err = jpeg_std_error(&jerr.mgr);
    jerr.mgr.error_exit = jpeg_error_exit;
    jerr.mgr.emit_message = jpeg_emit_message;

    if(setjmp(jerr.jump)) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_stdio_src(&cinfo, fp);
    jpeg_read_header(&cinfo, TRUE);
    cinfo.out_color_space = JCS_RGB;

    // libjpeg 的 DCT 缩放只有 1/1 1/2 1/4 1/8 这几档,但每一档都是省一整轮
    // 反 DCT 的,先用它把 4000×3000 这种拉到千位级,后面盒子滤波才有东西可算。
    int denom = 1;
    while(denom < 8 && ((int)cinfo.image_width / (denom * 2) > max_w ||
                        (int)cinfo.image_height / (denom * 2) > max_h))
        denom *= 2;
    cinfo.scale_num = 1;
    cinfo.scale_denom = denom;

    jpeg_start_decompress(&cinfo);

    int sw = (int)cinfo.output_width;
    int sh = (int)cinfo.output_height;
    if(sw <= 0 || sh <= 0) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    RowBox rows(sw, sh, fit_factor(sw, sh, max_w, max_h), out);
    std::vector<uint8_t> line((size_t)sw * cinfo.output_components);
    while(cinfo.output_scanline < cinfo.output_height) {
        JSAMPROW p = line.data();
        if(jpeg_read_scanlines(&cinfo, &p, 1) != 1) break;
        rows.push(line.data());
    }
    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    return true;
}

bool decode_png(FILE *fp, int max_w, int max_h, FmImage &out) {
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if(!png) return false;
    png_infop info = png_create_info_struct(png);
    if(!info) {
        png_destroy_read_struct(&png, nullptr, nullptr);
        return false;
    }
    if(setjmp(png_jmpbuf(png))) {
        png_destroy_read_struct(&png, &info, nullptr);
        return false;
    }

    png_init_io(png, fp);
    png_set_user_limits(png, 65535, 65535);
    png_read_info(png, info);

    png_uint_32 sw = 0, sh = 0;
    int depth = 0, color = 0;
    png_get_IHDR(png, info, &sw, &sh, &depth, &color, nullptr, nullptr, nullptr);
    if(sw == 0 || sh == 0) {
        png_destroy_read_struct(&png, &info, nullptr);
        return false;
    }

    // 统一成 8 位 RGB:16 位降 8、调色板展开、灰度转 RGB、去掉 alpha。
    if(depth == 16) png_set_scale_16(png);
    if(color == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if(color == PNG_COLOR_TYPE_GRAY && depth < 8) png_set_expand_gray_1_2_4_to_8(png);
    if(png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
    if(color == PNG_COLOR_TYPE_GRAY || color == PNG_COLOR_TYPE_GRAY_ALPHA)
        png_set_gray_to_rgb(png);
    png_set_strip_alpha(png);
    png_set_interlace_handling(png);
    png_read_update_info(png, info);

    RowBox rows((int)sw, (int)sh, fit_factor((int)sw, (int)sh, max_w, max_h), out);
    std::vector<uint8_t> line((size_t)png_get_rowbytes(png, info) + 8);
    for(png_uint_32 y = 0; y < sh; ++y) {
        png_read_row(png, line.data(), nullptr);
        rows.push(line.data());  // strip_alpha 之后行就是 RGB888
    }
    png_read_end(png, nullptr);
    png_destroy_read_struct(&png, &info, nullptr);
    return true;
}

bool decode_bmp(FILE *fp, int max_w, int max_h, FmImage &out) {
    uint8_t hdr[54];
    if(fread(hdr, 1, 54, fp) != 54) return false;
    if(hdr[0] != 'B' || hdr[1] != 'M') return false;

    uint32_t px_offset;
    int32_t w, h;
    uint16_t bpp;
    uint32_t compression;
    memcpy(&px_offset, hdr + 10, 4);
    memcpy(&w, hdr + 18, 4);
    memcpy(&h, hdr + 22, 4);
    memcpy(&bpp, hdr + 28, 2);
    memcpy(&compression, hdr + 30, 4);
    if(compression != 0 || (bpp != 24 && bpp != 32) || w <= 0 || h == 0) return false;

    const bool bottom_up = h > 0;
    const int sh = h > 0 ? h : -h;
    const int row_bytes = (int)(((size_t)bpp * w + 31) / 32) * 4;

    RowBox rows(w, sh, fit_factor(w, sh, max_w, max_h), out);
    std::vector<uint8_t> line(row_bytes);
    std::vector<uint8_t> rgb((size_t)w * 3);

    // 要按原顺序喂给 RowBox(它靠自己数行),所以从底往上的图先整份读进来再倒着走。
    // 一张 4000×3000 的 24 位 B 转过来是 36MB —— 太大就直接走「按需 seek」那条。
    if(!bottom_up) {
        fseek(fp, (long)px_offset, SEEK_SET);
        for(int y = 0; y < sh; ++y) {
            if(fread(line.data(), 1, row_bytes, fp) != (size_t)row_bytes) return false;
            for(int x = 0; x < w; ++x) {
                const uint8_t *p = line.data() + (size_t)x * (bpp / 8);
                rgb[(size_t)x * 3 + 0] = p[2];
                rgb[(size_t)x * 3 + 1] = p[1];
                rgb[(size_t)x * 3 + 2] = p[0];
            }
            rows.push(rgb.data());
        }
        return true;
    }

    // 自底向上:BMP 里第 y 行对应图像的 (sh-1-y) 行。逐行 seek 读,内存只要一行。
    std::vector<uint8_t> stored(line.size());
    long base = (long)px_offset;
    for(int y = 0; y < sh; ++y) {
        fseek(fp, base + (long)(sh - 1 - y) * row_bytes, SEEK_SET);
        if(fread(stored.data(), 1, row_bytes, fp) != (size_t)row_bytes) return false;
        for(int x = 0; x < w; ++x) {
            const uint8_t *p = stored.data() + (size_t)x * (bpp / 8);
            rgb[(size_t)x * 3 + 0] = p[2];
            rgb[(size_t)x * 3 + 1] = p[1];
            rgb[(size_t)x * 3 + 2] = p[0];
        }
        rows.push(rgb.data());
    }
    return true;
}

// giflib 只肯「整份 slurp」,没有行接口。超过这个像素数就不在本地解了,交给
// ffmpeg —— 那里可以在解码时顺手缩放,不至于为一张图吃掉几十 MB。
constexpr long kMaxGifPixels = 16L * 1000 * 1000;

bool decode_gif(const char *path, int max_w, int max_h, FmImage &out) {
    int err = 0;
    GifFileType *gif = DGifOpenFileName(path, &err);
    if(!gif) return false;
    if(DGifSlurp(gif) != GIF_OK) {
        DGifCloseFile(gif, &err);
        return false;
    }

    const SavedImage *img = &gif->SavedImages[0];
    const ColorMapObject *cmap = img->ImageDesc.ColorMap ? img->ImageDesc.ColorMap : gif->SColorMap;
    const int sw = img->ImageDesc.Width;
    const int sh = img->ImageDesc.Height;
    const int iw = gif->SWidth;
    const int ih = gif->SHeight;
    if(!cmap || sw <= 0 || sh <= 0 || iw <= 0 || ih <= 0 ||
       (long)iw * ih > kMaxGifPixels) {
        DGifCloseFile(gif, &err);
        return false;
    }

    RowBox rows(iw, ih, fit_factor(iw, ih, max_w, max_h), out);
    std::vector<uint8_t> line((size_t)iw * 3, 0);
    const int off_x = img->ImageDesc.Left;
    const int off_y = img->ImageDesc.Top;
    for(int y = 0; y < ih; ++y) {
        // 第一帧可能只覆盖画布的一部分,其余按背景色(索引 0)算。
        if(y >= off_y && y < off_y + sh) {
            const GifByteType *src = img->RasterBits + (size_t)(y - off_y) * sw;
            for(int x = 0; x < sw; ++x) {
                int c = src[x];
                if(c >= cmap->ColorCount) c = 0;
                const GifColorType &col = cmap->Colors[c];
                uint8_t *p = line.data() + (size_t)(x + off_x) * 3;
                p[0] = col.Red;
                p[1] = col.Green;
                p[2] = col.Blue;
            }
        }
        rows.push(line.data());
    }
    DGifCloseFile(gif, &err);
    return true;
}

// ---------------------------------------------------------------------------
// 兜底:ffmpeg 子进程解一帧。webp/tiff/avif 这些本地没链库的格式走这条。
// ---------------------------------------------------------------------------

bool decode_via_ffmpeg(const std::string &path, int max_w, int max_h, FmImage &out,
                       std::string &err) {
    // 得先知道源尺寸才能算目标尺寸 —— rawvideo 管道里没有尺寸信息。
    std::string probe = process::run_capture(
        {"ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries",
         "stream=width,height", "-of", "csv=p=0:s=x", path},
        15000);
    int sw = 0, sh = 0;
    if(sscanf(probe.c_str(), "%dx%d", &sw, &sh) != 2 || sw <= 0 || sh <= 0) {
        err = "ffprobe 读不出图片尺寸";
        return false;
    }

    // 等比缩到框内:两个方向取更小的那个比例。
    double scale = 1.0;
    if(sw > max_w) scale = (double)max_w / sw;
    if(sh > max_h) {
        double s2 = (double)max_h / sh;
        if(s2 < scale) scale = s2;
    }
    int tw = (int)(sw * scale);
    int th = (int)(sh * scale);
    if(tw < 1) tw = 1;
    if(th < 1) th = 1;

    char filter[128];
    snprintf(filter, sizeof(filter), "scale=%d:%d:flags=bilinear", tw, th);

    std::string raw = process::run_capture(
        {"ffmpeg", "-v", "error", "-i", path, "-frames:v", "1", "-an", "-vf", filter,
         "-pix_fmt", "rgb565le", "-f", "rawvideo", "-"},
        30000);

    size_t need = (size_t)tw * th * 2;
    if(raw.size() < need) {
        err = "ffmpeg 解码失败";
        return false;
    }

    // rgb565le 就是 LVGL 认的那种 565 排布,直接搬。
    out.w = tw;
    out.h = th;
    out.px.resize((size_t)tw * th);
    memcpy(out.px.data(), raw.data(), need);
    return true;
}

enum class Magic { Unknown, Jpeg, Png, Gif, Bmp };

Magic sniff(FILE *fp) {
    uint8_t b[16] = {0};
    size_t n = fread(b, 1, sizeof(b), fp);
    rewind(fp);
    if(n < 4) return Magic::Unknown;
    if(b[0] == 0xFF && b[1] == 0xD8) return Magic::Jpeg;
    if(b[0] == 0x89 && b[1] == 'P' && b[2] == 'N' && b[3] == 'G') return Magic::Png;
    if(b[0] == 'G' && b[1] == 'I' && b[2] == 'F' && b[3] == '8') return Magic::Gif;
    if(b[0] == 'B' && b[1] == 'M') return Magic::Bmp;
    return Magic::Unknown;
}

}  // namespace

bool fm_image_load(const std::string &path, FmImage &out, int max_w, int max_h,
                   std::string &err) {
    out.reset();
    err.clear();
    if(max_w < 1) max_w = 1;
    if(max_h < 1) max_h = 1;

    FILE *fp = fopen(path.c_str(), "rb");
    if(!fp) {
        err = "打开失败";
        return false;
    }

    const Magic magic = sniff(fp);
    bool ok = false;
    switch(magic) {
        case Magic::Jpeg: ok = decode_jpeg(fp, max_w, max_h, out); break;
        case Magic::Png: ok = decode_png(fp, max_w, max_h, out); break;
        case Magic::Bmp: ok = decode_bmp(fp, max_w, max_h, out); break;
        case Magic::Gif: break;  // 走下面的文件名接口
        case Magic::Unknown: break;
    }
    fclose(fp);

    if(!ok && (magic == Magic::Gif || magic == Magic::Unknown))
        ok = decode_gif(path.c_str(), max_w, max_h, out);

    if(!ok || !out.ok()) {
        out.reset();
        // 本地解不动就交给 ffmpeg。它认的格式比这三个库加起来还多。
        if(decode_via_ffmpeg(path, max_w, max_h, out, err)) return true;
        if(err.empty()) err = "不支持的图片格式";
        out.reset();
        return false;
    }
    return true;
}
