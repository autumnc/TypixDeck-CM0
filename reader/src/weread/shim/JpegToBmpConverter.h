#pragma once

// 见 PngToBmpConverter.h:墨水屏那套转 BMP 的活儿我们不做,实现是原样照抄字节。

#include "HalStorage.h"

class JpegToBmpConverter {
public:
    static bool jpegFileToBmpStreamWithSize(HalFile &jpegFile, HalFile &bmpOut, int targetMaxWidth,
                                            int targetMaxHeight);
    static bool jpegFileTo1BitBmpStreamWithSize(HalFile &jpegFile, HalFile &bmpOut, int targetMaxWidth,
                                                int targetMaxHeight);
};
