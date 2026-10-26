#pragma once
#include <algorithm>
#include <cstdint>
#include <functional>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

// YUV4MPEG2(ffmpeg 的 yuv4mpegpipe)的有界流式解码器:回调只会看到**完整**的一帧,
// 和管道读到的边界无关。
//
// 上游那份限死 512×288(MPlayer 的输出)。这边是 ffmpeg 出图,360p 就是 640×360,
// 所以放宽到 1920×1088 —— 上限的意义是别让一个坏掉的头把 pixels_ 撑爆。
// 输出直接是 RGB565(和 /dev/fb0 同格式),不是 ARGB8888:缩放那一趟每帧要过 589k
// 像素,让它退化成纯 16 位最近邻拷贝,比每像素再转一次颜色便宜得多。
class Y4mReader {
    enum State { Header, Marker, Pixels, Failed } state_ = Header;
    std::string line_, error_;
    std::vector<uint8_t> pixels_;
    std::vector<uint16_t> rgb_;
    size_t received_ = 0;
    int width_ = 0, height_ = 0, aspect_n_ = 1, aspect_d_ = 1;
    uint64_t count_ = 0;
    int64_t pts_ = std::numeric_limits<int64_t>::min();

    bool fail(const char *why) { state_ = Failed; error_ = why; return false; }

    bool header() {
        width_ = height_ = 0;
        aspect_n_ = aspect_d_ = 1;
        std::istringstream in(line_);
        std::string word;
        in >> word;
        if(word != "YUV4MPEG2") return fail("Missing YUV4MPEG2 header");
        bool progressive = true, color = true;
        while(in >> word) {
            try {
                if(word[0] == 'W') width_ = std::stoi(word.substr(1));
                else if(word[0] == 'H') height_ = std::stoi(word.substr(1));
                else if(word[0] == 'I') progressive = word == "Ip" || word == "I?";
                else if(word[0] == 'C') color = word == "C420" || word == "C420jpeg" ||
                                               word == "C420mpeg2" || word == "C420paldv";
                else if(word[0] == 'A') {
                    auto colon = word.find(':');
                    if(colon == std::string::npos) return fail("Invalid pixel aspect ratio");
                    aspect_n_ = std::stoi(word.substr(1, colon - 1));
                    aspect_d_ = std::stoi(word.substr(colon + 1));
                }
            } catch(...) { return fail("Invalid YUV frame header"); }
        }
        if(width_ < 2 || height_ < 2 || width_ > 1920 || height_ > 1088 ||
           (width_ % 2) || (height_ % 2) || !progressive || !color)
            return fail("Expected progressive YUV420 at up to 1920 x 1088");
        if(aspect_n_ <= 0 || aspect_d_ <= 0) aspect_n_ = aspect_d_ = 1;
        if(aspect_n_ > 1000000 || aspect_d_ > 1000000) return fail("Pixel aspect ratio out of range");
        pixels_.resize(size_t(width_) * height_ * 3 / 2);
        rgb_.resize(size_t(width_) * height_);
        state_ = Marker;
        return true;
    }

    // 每帧都跑,是这条链上最热的一段:640×360 一帧就是 23 万像素。色度那几项乘的是
    // 固定的系数,先在 256 项表里算好,内层就只剩加法和移位。表按原始字节(0..255)索引,
    // -128 的偏置已经并进系数里,省得每个像素再做一次减法。
    //
    // 表用函数内 static(C++11 起是线程安全的),只建一次。
    struct ChromaTables {
        int rv[256], gu[256], gv[256], bu[256];
        ChromaTables() {
            for(int i = 0; i < 256; i++) {
                const int c = i - 128;
                rv[i] = 409 * c;
                gu[i] = -100 * c;
                gv[i] = -208 * c;
                bu[i] = 516 * c;
            }
        }
    };

    void convert() {
        static const ChromaTables tab;
        const auto n = size_t(width_) * height_;
        const auto *u = pixels_.data() + n, *v = u + n / 4;
        const auto half_w = size_t(width_ / 2);
        auto clamp = [](int x) { return std::clamp(x, 0, 255); };
        for(int y = 0; y < height_; y++) {
            const uint8_t *yrow = pixels_.data() + size_t(y) * width_;
            const uint8_t *urow = u + size_t(y / 2) * half_w;
            const uint8_t *vrow = v + size_t(y / 2) * half_w;
            uint16_t *out = rgb_.data() + size_t(y) * width_;
            for(int x = 0; x < width_; x++) {
                const int yy = 298 * (int(yrow[x]) - 16);
                const int uu = urow[x / 2], vv = vrow[x / 2];
                const int r = clamp((yy + tab.rv[vv] + 128) >> 8);
                const int g = clamp((yy + tab.gu[uu] + tab.gv[vv] + 128) >> 8);
                const int b = clamp((yy + tab.bu[uu] + 128) >> 8);
                out[x] = uint16_t(((r & 0xf8) << 8) | ((g & 0xfc) << 3) | (b >> 3));
            }
        }
    }

public:
    // 回调参数:RGB565 像素、宽、高、像素宽高比的分子/分母。
    using Frame = std::function<void(const uint16_t *, int, int, int, int)>;

    bool feed(const uint8_t *data, size_t size, const Frame &frame) {
        while(size && state_ != Failed) {
            if(state_ == Pixels) {
                const size_t n = std::min(size, pixels_.size() - received_);
                std::copy_n(data, n, pixels_.data() + received_);
                data += n;
                size -= n;
                received_ += n;
                if(received_ == pixels_.size()) {
                    convert();
                    ++count_;
                    frame(rgb_.data(), width_, height_, aspect_n_, aspect_d_);
                    state_ = Marker;
                }
            } else {
                const char c = char(*data++);
                --size;
                if(c == '\n') {
                    if(state_ == Header || line_.rfind("YUV4MPEG2 ", 0) == 0) {
                        if(!header()) return false;
                    } else if(line_ == "FRAME" || line_.rfind("FRAME ", 0) == 0) {
                        pts_ = std::numeric_limits<int64_t>::min();
                        auto pos = line_.find(" Xpts=");
                        if(pos != std::string::npos) {
                            try { pts_ = std::stoll(line_.substr(pos + 6)); }
                            catch(...) { return fail("Invalid frame timestamp"); }
                        }
                        received_ = 0;
                        state_ = Pixels;
                    } else {
                        return fail("Invalid YUV frame boundary");
                    }
                    line_.clear();
                } else {
                    if(line_.size() >= 1024) return fail("YUV header too long");
                    line_ += c;
                }
            }
        }
        return state_ != Failed;
    }

    const std::string &error() const { return error_; }
    uint64_t frames() const { return count_; }
    int width() const { return width_; }
    int height() const { return height_; }
    int aspect_n() const { return aspect_n_; }
    int aspect_d() const { return aspect_d_; }
    bool ready() const { return state_ != Header; }
    // 刚 convert() 出来的那一帧。给出去是为了让调用方 std::swap 走,省掉每帧 MB 级的拷贝;
    // 换走之后记着 resize 回来,下一帧 convert() 才写得进去。
    std::vector<uint16_t> &buffer() { return rgb_; }
};
