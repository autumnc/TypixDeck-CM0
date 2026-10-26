#pragma once

// 上游 PngToBmpConverter 把封面 PNG 缩成墨水屏要的 BMP 流。这边是彩色 LCD,
// LVGL 直接吃 PNG/JPEG,不需要中间那一步 —— 所以实现只是把字节照抄一份
// (见 BitmapConvertPassThrough.cpp),缩放交给 LVGL 画的时候做。
//
// 不能返回 false:调用点(WeReadClient.cpp 的 convertCoverSource)把 false 当
// 「转不出来」,会连源文件一起删掉,封面就再也留不下来了。

#include "HalStorage.h"

class PngToBmpConverter {
public:
    static bool pngFileToBmpStreamWithSize(HalFile &pngFile, HalFile &bmpOut, int targetMaxWidth,
                                           int targetMaxHeight);
    static bool pngFileTo1BitBmpStreamWithSize(HalFile &pngFile, HalFile &bmpOut, int targetMaxWidth,
                                               int targetMaxHeight);
};
