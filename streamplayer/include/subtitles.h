#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// 字幕:WebVTT 文本 + PGS 位图,都是纯逻辑(无网络、无平台依赖),从上游一字不改地
// 搬过来。改的只有 bitmap() 里两个与屏幕尺寸绑定的上限常量(见 subtitles.cpp)。
namespace subtitles {
// 字幕时间永远是源时间轴,单位 100ns ticks。
struct Object {
    int width = 0, height = 0;
    size_t expected = 0;
    std::vector<uint8_t> rle;
};
struct Placement {
    std::shared_ptr<const Object> object;
    int x = 0, y = 0, crop_x = 0, crop_y = 0, crop_w = 0, crop_h = 0;
};
struct Cue {
    int64_t start = 0, end = 0;
    std::string text;
    std::array<uint32_t, 256> palette{};
    std::vector<Placement> objects;
};
struct Window {
    int64_t start = 0, end = 0;
    std::vector<Cue> cues;
};
struct Image {
    int width = 0, height = 0;
    std::vector<uint32_t> pixels;  // ARGB,0 = 透明
};

Window vtt(const std::string &body, int64_t start, int64_t end);
Window pgs(const std::string &body, int64_t start, int64_t end);
std::string text_at(const Window &, int64_t ticks);
const Cue *bitmap_at(const Window &, int64_t ticks);
// 只解码当前可见的那条 cue;其余 cue 保持压缩的 palette/RLE 形态。
Image bitmap(const Cue &, int font_size = 32);
bool pgs_codec(std::string codec);
bool text_codec(std::string codec);
}  // namespace subtitles
