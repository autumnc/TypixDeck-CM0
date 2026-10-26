#pragma once
#include <algorithm>
#include <cstdint>
#include <functional>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

// 流式解析 ffmpeg 的 YUV4MPEG2 输出:不管管道这一次读回来的是半个帧头、一帧、
// 还是一帧半,回调都只在整数帧边界上被调一次,拿到的永远是完整的一帧。
//
// 与上游(C1 Max)的差别只有尺寸上限。上游按 340x800 的屏卡在 512x288;TypixDeck 是
// 1024x768,转码请求也按这个盒子发,所以上限放到 2048x2048 / 240 万像素。上限本身
// 不能省 —— 尺寸是从流里读来的,pixels_/rgb_ 按它 malloc,一个坏帧头就能把内存吃光。
class Y4mReader {
public:
    // rgb 是 0xffRRGGBB。aspect_n/aspect_d 是像素宽高比(ffmpeg 通常给 1:1)。
    using Frame = std::function<void(const uint32_t *, int, int, int, int)>;

    bool feed(const uint8_t *data, size_t size, const Frame &frame);

    const std::string &error() const { return error_; }
    uint64_t frames() const { return count_; }
    // MPEG-TS 的 90 kHz 时钟。ffmpeg 的 yuv4mpegpipe 不带 Xpts,所以恒为 INT64_MIN ——
    // 时间轴改走 ffmpeg 的 -progress,这个只给「上游那种自带 PTS 的源」留着。
    int64_t pts() const { return pts_; }
    // 帧率来自帧头,只在没有音轨、需要自己配速时用得上。
    int fps_num() const { return fps_n_; }
    int fps_den() const { return fps_d_; }

private:
    enum State { Header, Marker, Pixels, Failed };

    bool fail(const char *why) {
        state_ = Failed;
        error_ = why;
        return false;
    }
    bool header();
    void convert();

    State state_ = Header;
    std::string line_, error_;
    std::vector<uint8_t> pixels_;
    std::vector<uint32_t> rgb_;
    size_t received_ = 0;
    int width_ = 0, height_ = 0, aspect_n_ = 1, aspect_d_ = 1;
    int fps_n_ = 0, fps_d_ = 0;
    uint64_t count_ = 0;
    int64_t pts_ = std::numeric_limits<int64_t>::min();
};

inline bool Y4mReader::header() {
    width_ = height_ = 0;
    aspect_n_ = aspect_d_ = 1;
    fps_n_ = fps_d_ = 0;
    std::istringstream in(line_);
    std::string word;
    in >> word;
    if(word != "YUV4MPEG2") return fail("Missing YUV4MPEG2 header");
    bool progressive = true, color = true;
    while(in >> word) {
        if(word.empty()) continue;
        try {
            if(word[0] == 'W') width_ = std::stoi(word.substr(1));
            else if(word[0] == 'H') height_ = std::stoi(word.substr(1));
            else if(word[0] == 'I') progressive = word == "Ip" || word == "I?";
            else if(word[0] == 'C') color = word == "C420" || word == "C420jpeg" ||
                                            word == "C420mpeg2" || word == "C420paldv";
            else if(word[0] == 'F') {
                auto colon = word.find(':');
                if(colon == std::string::npos) throw std::runtime_error("bad fps");
                fps_n_ = std::stoi(word.substr(1, colon - 1));
                fps_d_ = std::stoi(word.substr(colon + 1));
            } else if(word[0] == 'A') {
                auto colon = word.find(':');
                if(colon == std::string::npos) return fail("Invalid pixel aspect ratio");
                aspect_n_ = std::stoi(word.substr(1, colon - 1));
                aspect_d_ = std::stoi(word.substr(colon + 1));
            }
        } catch(...) { return fail("Invalid YUV frame header"); }
    }
    // 每帧的像素数也卡一道:2048x2048 的头过得了单边检查,却要 rgb_ 开 16MB。
    const size_t pixels = size_t(width_) * size_t(height_);
    if(width_ < 2 || height_ < 2 || width_ > 2048 || height_ > 2048 ||
       pixels > size_t(2400) * 1000 || (width_ % 2) || (height_ % 2) || !progressive || !color)
        return fail("Expected progressive YUV420 at up to 1024 x 768");
    if(aspect_n_ <= 0 || aspect_d_ <= 0) aspect_n_ = aspect_d_ = 1;
    if(aspect_n_ > 1000000 || aspect_d_ > 1000000) return fail("Pixel aspect ratio out of range");
    if(fps_n_ <= 0 || fps_d_ <= 0 || fps_n_ > 1000 || fps_d_ > 1000) fps_n_ = fps_d_ = 0;
    pixels_.resize(size_t(width_) * height_ * 3 / 2);
    rgb_.resize(size_t(width_) * height_);
    state_ = Marker;
    return true;
}

inline void Y4mReader::convert() {
    auto n = size_t(width_) * height_;
    const auto *u = pixels_.data() + n, *v = u + n / 4;
    auto clamp = [](int x) { return uint32_t(std::clamp(x, 0, 255)); };
    for(int y = 0; y < height_; y++)
        for(int x = 0; x < width_; x++) {
            size_t i = size_t(y) * width_ + x, c = size_t(y / 2) * (width_ / 2) + x / 2;
            int yy = 298 * (int(pixels_[i]) - 16), uu = int(u[c]) - 128, vv = int(v[c]) - 128;
            rgb_[i] = 0xff000000 | (clamp((yy + 409 * vv + 128) >> 8) << 16) |
                      (clamp((yy - 100 * uu - 208 * vv + 128) >> 8) << 8) |
                      clamp((yy + 516 * uu + 128) >> 8);
        }
}

inline bool Y4mReader::feed(const uint8_t *data, size_t size, const Frame &frame) {
    while(size && state_ != Failed) {
        if(state_ == Pixels) {
            size_t n = std::min(size, pixels_.size() - received_);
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
            char c = char(*data++);
            --size;
            if(c == '\n') {
                if(state_ == Header || line_.rfind("YUV4MPEG2 ", 0) == 0) {
                    if(!header()) return false;
                } else if(line_ == "FRAME" || line_.rfind("FRAME ", 0) == 0) {
                    pts_ = std::numeric_limits<int64_t>::min();
                    auto pos = line_.find(" Xpts=");
                    if(pos != std::string::npos) {
                        try {
                            pts_ = std::stoll(line_.substr(pos + 6));
                        } catch(...) { return fail("Invalid frame timestamp"); }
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
