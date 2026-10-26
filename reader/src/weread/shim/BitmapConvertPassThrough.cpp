// 上游这两个转换器把下载到的封面转成墨水屏吃的 BMP 流(逐像素、按目标尺寸缩放)。
// 这边是彩色 LCD,LVGL 自带 tjpgd/lodepng 解码器,能吃原始 JPEG/PNG —— 所以不做
// 转换,原样搬过去就算完成。
//
// 为什么不能像最初那样直接返回 false:WeReadClient 的 convertCoverSource() 对失败
// 的处理是「把半成品和源文件一起删掉,当这本书没有封面继续走」。返回 false 就等于
// 封面永远留不下来。返回 true 并把字节照抄,`cover.v2.bmp` 里放的就是原始
// JPEG/PNG 流 —— LVGL 按魔数选解码器,扩展名是什么无所谓。

#include "JpegToBmpConverter.h"
#include "PngToBmpConverter.h"

namespace {

// 封面是几十 KB 级的小图,64 KB 的栈上缓冲一趟就搬完了。
constexpr size_t kChunk = 64 * 1024;

bool copyThrough(HalFile &src, HalFile &dst) {
    uint8_t buffer[kChunk];
    for(;;) {
        const int got = src.read(buffer, sizeof(buffer));
        if(got < 0) return false;
        if(got == 0) return true;
        if(dst.write(buffer, static_cast<size_t>(got)) != static_cast<size_t>(got)) return false;
    }
}

}  // namespace

bool PngToBmpConverter::pngFileToBmpStreamWithSize(HalFile &pngFile, HalFile &bmpOut, int targetMaxWidth,
                                                   int targetMaxHeight) {
    (void)targetMaxWidth;
    (void)targetMaxHeight;
    return copyThrough(pngFile, bmpOut);
}

bool PngToBmpConverter::pngFileTo1BitBmpStreamWithSize(HalFile &pngFile, HalFile &bmpOut, int targetMaxWidth,
                                                       int targetMaxHeight) {
    return pngFileToBmpStreamWithSize(pngFile, bmpOut, targetMaxWidth, targetMaxHeight);
}

bool JpegToBmpConverter::jpegFileToBmpStreamWithSize(HalFile &jpegFile, HalFile &bmpOut, int targetMaxWidth,
                                                     int targetMaxHeight) {
    (void)targetMaxWidth;
    (void)targetMaxHeight;
    return copyThrough(jpegFile, bmpOut);
}

bool JpegToBmpConverter::jpegFileTo1BitBmpStreamWithSize(HalFile &jpegFile, HalFile &bmpOut, int targetMaxWidth,
                                                         int targetMaxHeight) {
    return jpegFileToBmpStreamWithSize(jpegFile, bmpOut, targetMaxWidth, targetMaxHeight);
}
