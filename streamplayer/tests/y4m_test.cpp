// Y4mReader 的本机单元测试。ffmpeg 的 yuv4mpegpipe 输出是唯一会喂给它的东西,所以
// 这里自己拼帧头/FRAME 标记,把「读回来的字节怎么切都能解出完整的帧」这条钉死 ——
// 管道是流,切点在哪完全看调度。
#include "y4m.h"

#include <algorithm>
#include <cassert>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

static std::string header(int width, int height, const std::string &tail) {
    return "YUV4MPEG2 W" + std::to_string(width) + " H" + std::to_string(height) + tail + "\n";
}

// ffmpeg 默认给 4:2:0 写的是 C420mpeg2,还带一个我们不认也不该在意的 XYSCSS。
static std::string frame(int width, int height, unsigned char y, unsigned char u,
                        unsigned char v) {
    std::string bytes = "FRAME\n";
    bytes.append(size_t(width) * size_t(height), char(y));
    bytes.append(size_t(width) * size_t(height) / 4, char(u));
    bytes.append(size_t(width) * size_t(height) / 4, char(v));
    return bytes;
}

struct Collected {
    std::vector<uint32_t> pixels;
    int width = 0, height = 0, aspect_n = 0, aspect_d = 0;
    int count = 0;
};

static void feed_all(Y4mReader &reader, const std::string &bytes, size_t chunk,
                     Collected *collected) {
    for(size_t offset = 0; offset < bytes.size(); offset += chunk) {
        const size_t size = std::min(chunk, bytes.size() - offset);
        const bool ok = reader.feed(reinterpret_cast<const uint8_t *>(bytes.data()) + offset, size,
                                    [collected](const uint32_t *rgb, int w, int h, int an, int ad) {
                                        collected->pixels.assign(rgb, rgb + size_t(w) * size_t(h));
                                        collected->width = w;
                                        collected->height = h;
                                        collected->aspect_n = an;
                                        collected->aspect_d = ad;
                                        ++collected->count;
                                    });
        assert(ok);
    }
}

static void rejects(const std::string &bytes, const char *why) {
    Y4mReader reader;
    Collected collected;
    const bool ok = reader.feed(reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size(),
                                [&collected](const uint32_t *, int, int, int, int) {
                                    ++collected.count;
                                });
    assert(!ok);
    assert(!reader.error().empty());
    assert(collected.count == 0);
    (void)why;
}

int main() {
    // 1) 帧头字段。ffmpeg 那条命令行出来的头就长这样(带 XYSCSS 之类我们不认的词)。
    {
        Y4mReader reader;
        Collected collected;
        const std::string bytes =
            header(4, 4, " F24:1 Ip A1:1 C420mpeg2 XYSCSS=420MPEG2") + frame(4, 4, 235, 128, 128) +
            frame(4, 4, 16, 128, 128);
        feed_all(reader, bytes, bytes.size(), &collected);
        assert(reader.frames() == 2);
        assert(collected.count == 2);
        assert(collected.width == 4 && collected.height == 4);
        assert(reader.fps_num() == 24 && reader.fps_den() == 1);
        assert(reader.pts() == std::numeric_limits<int64_t>::min());  // y4m 不带 PTS
        // 回调每次覆盖 collected.pixels,所以这里留下的是第二帧:Y=16/U=V=128 → 纯黑。
        for(uint32_t pixel : collected.pixels) assert(pixel == 0xff000000u);
    }
    {
        Y4mReader reader;
        Collected collected;
        const std::string bytes = header(2, 2, " F30:1 Ip C420") + frame(2, 2, 235, 128, 128);
        feed_all(reader, bytes, bytes.size(), &collected);
        assert(collected.count == 1);
        for(uint32_t pixel : collected.pixels) assert(pixel == 0xffffffffu);
    }

    // 2) 切点任意:一个字节一个字节地喂,结果必须一模一样。管道读回来的边界不可控。
    {
        Y4mReader reader;
        Collected collected;
        const std::string bytes = header(4, 2, " F25:1 Ip C420jpeg") + frame(4, 2, 100, 90, 200) +
                                  frame(4, 2, 235, 128, 128);
        feed_all(reader, bytes, 1, &collected);
        assert(reader.frames() == 2);
        assert(collected.count == 2);
        assert(collected.pixels.size() == 8);
    }

    // 3) 像素宽高比:合法值原样给出,A0:0 这类非法值退回 1:1(A= 缺省也是)。
    {
        Y4mReader reader;
        Collected collected;
        const std::string bytes = header(2, 2, " F24:1 Ip A40:33 C420mpeg2") +
                                  frame(2, 2, 128, 128, 128) + header(2, 2, " F24:1 Ip A0:0 C420paldv") +
                                  frame(2, 2, 128, 128, 128);
        feed_all(reader, bytes, 7, &collected);
        assert(collected.count == 2);
        assert(collected.aspect_n == 1 && collected.aspect_d == 1);
    }
    {
        Y4mReader reader;
        Collected collected;
        const std::string bytes = header(2, 2, " A4:3 F24:1 Ip C420") + frame(2, 2, 128, 128, 128);
        feed_all(reader, bytes, bytes.size(), &collected);
        assert(collected.aspect_n == 4 && collected.aspect_d == 3);
    }

    // 4) 帧率:不写 F 时留 0/0 —— 调用方据此决定「不自己配速」,而不是拿 1:1 当 1fps。
    {
        Y4mReader reader;
        Collected collected;
        const std::string bytes = header(2, 2, " Ip C420") + frame(2, 2, 128, 128, 128);
        feed_all(reader, bytes, bytes.size(), &collected);
        assert(collected.count == 1);
        assert(reader.fps_num() == 0 && reader.fps_den() == 0);
    }

    // 5) Xpts:只有自带 PTS 的源才会写,ffmpeg 不写。写了就要认。
    {
        Y4mReader reader;
        Collected collected;
        std::string bytes = header(2, 2, " F24:1 Ip C420");
        bytes += "FRAME Xpts=90000\n";
        bytes.append(4, char(128));
        bytes.append(1, char(128));
        bytes.append(1, char(128));
        feed_all(reader, bytes, bytes.size(), &collected);
        assert(reader.pts() == 90000);
    }

    // 6) 该拒的都拒:不是 YUV4MPEG2、隔行、非 4:2:0、奇数宽、超上限、坏帧边界。
    rejects("not a y4m file\n", "missing header");
    rejects(header(2, 2, " F24:1 It C420") + frame(2, 2, 128, 128, 128), "interlaced");
    rejects(header(2, 2, " F24:1 Ip C444") + frame(2, 2, 128, 128, 128), "not 420");
    rejects(header(3, 2, " F24:1 Ip C420") + frame(2, 2, 128, 128, 128), "odd width");
    rejects(header(2049, 2, " F24:1 Ip C420") + frame(2, 2, 128, 128, 128), "too wide");
    // 单边都不超,但乘起来超像素上限 —— 这一档是防「一个坏头直接 malloc 十几 MB」的。
    rejects(header(2048, 2048, " F24:1 Ip C420") + frame(2, 2, 128, 128, 128), "too many pixels");
    rejects(header(2, 2, " F24:1 Ip C420") + "NOPE\n", "bad frame marker");
    // 1024x768(本工程的转码尺寸)必须在上限之内。
    {
        Y4mReader reader;
        Collected collected;
        const std::string bytes = header(1024, 768, " F24:1 Ip C420mpeg2") +
                                  frame(1024, 768, 128, 128, 128);
        feed_all(reader, bytes, 4096, &collected);
        assert(collected.count == 1);
        assert(collected.width == 1024 && collected.height == 768);
        assert(reader.frames() == 1);
    }
    // 帧头行本身太长(没有换行)也要拒,不能一直往 line_ 里塞。
    {
        Y4mReader reader;
        const std::string bytes = "YUV4MPEG2 W2 H2 " + std::string(2048, 'x');
        assert(!reader.feed(reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size(),
                            [](const uint32_t *, int, int, int, int) {}));
        assert(!reader.error().empty());
    }
    // 失败之后不该再往下走:同一个 reader 再喂字节仍然返回 false。
    {
        Y4mReader reader;
        const std::string bad = "garbage\n";
        assert(!reader.feed(reinterpret_cast<const uint8_t *>(bad.data()), bad.size(),
                            [](const uint32_t *, int, int, int, int) {}));
        assert(!reader.feed(reinterpret_cast<const uint8_t *>(bad.data()), bad.size(),
                            [](const uint32_t *, int, int, int, int) {}));
        assert(!reader.error().empty());
    }

    std::cout << "y4m: 帧头/F 帧率/A 宽高比/任意切点/Xpts/尺寸上限/坏输入 全部通过\n";
    return 0;
}
