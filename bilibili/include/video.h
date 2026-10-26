#pragma once

#include "y4m.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace bili {

struct Stream;

// 播放一集 360p 单文件 MP4。
//
// 画面:ffmpeg 子进程把视频导成 yuv4mpegpipe 写到 pipe:3,这边读完一帧就转成
// ARGB8888 并按界面给的视口尺寸缩放。
// 声音:同一条 ffmpeg 命令的第二个输出直接喂 ALSA(-f alsa default)。ALSA 在缓冲区
// 满时会阻塞,于是整个 ffmpeg 被压到实时速率 —— 音画同步交给 ffmpeg 自己,
// 这边不做 PTS 调度。没有音轨时靠 -readrate 1 兜底,否则无声视频会飞出 16 倍速。
//
// 暂停是 SIGSTOP 整个进程组(ffmpeg 没有运行期暂停接口);跳转是带 -ss 重启。
class VideoPlayer {
public:
    ~VideoPlayer();

    void start(const Stream &stream);
    void stop();
    void pause();
    void seek(double seconds);
    // 主循环每圈调:读管道 → 收帧 → 收子进程 stderr → 更新位置/判结束。
    void poll();

    bool active() const { return pid_ > 0; }
    bool paused = false, loaded = false, ended = false;
    double position = 0;   // 秒,按墙上时钟推(音频把它钉在实时速率上)
    int duration = 0;
    std::string error;

    uint64_t frames() const { return reader_.frames(); }

    // 最近一帧缩放后的 RGB565(和 /dev/fb0 同格式)。serial() 每帧自增,界面靠它判断要不要重画。
    const uint16_t *pixels() const { return scaled_.data(); }
    int pixel_w() const { return view_w_; }
    int pixel_h() const { return view_h_; }
    uint32_t serial() const { return serial_; }
    int source_w() const { return src_w_; }
    int source_h() const { return src_h_; }

    // 界面按版面算好缩放目标;视频还在跑时改会立刻按新尺寸重排当前这一帧。
    void set_viewport(int w, int h);

private:
    bool spawn(double start_seconds);
    void reap();
    void read_pipe();
    void read_console();
    // 把 last_src_ 按当前视口重排进 scaled_。x 映射表跟着 (src_w_, view_w_) 缓存。
    void rescale();

    pid_t pid_ = -1;
    int console_ = -1;   // 子进程 stdout+stderr 的读端
    int pipe_ = -1;      // pipe:3 的读端
    std::string url_;
    std::string lines_;
    // ffmpeg 最后一条非空 stderr。它退出时若一帧都没解出来,把这条带上 —— 没有它,
    // 现场只剩一句「打开失败」,而真正的原因(403/找不到设备/解码器缺失)全被吞了。
    std::string ffmpeg_tail_;
    std::vector<uint8_t> buf_;
    Y4mReader reader_;
    // 最近一帧的原始(未缩放)RGB565。改视口尺寸时要拿它重排一次,否则画面会停在旧尺寸上。
    std::vector<uint16_t> last_src_;
    // 缩放后的 RGB565,和 /dev/fb0 同格式:canvas 不必再做 alpha 混合 + 格式转换,
    // LVGL 一次整行拷贝就落到画布(实测这是播放时最大的一笔 CPU)。
    std::vector<uint16_t> scaled_;
    // 最近邻缩放的 x 映射表 + 它对应的 (源宽, 视口宽)。这两个不变就一直用旧表。
    std::vector<int> sx_;
    int sx_src_w_ = 0, sx_view_w_ = 0;
    int view_w_ = 0, view_h_ = 0;
    int src_w_ = 0, src_h_ = 0;
    uint32_t serial_ = 0;
    // 位置累加器:暂停期间墙钟在走,但媒体位置不动。
    double pos_base_ = 0;
    uint32_t started_ = 0, last_frame_ = 0, last_stats_ = 0;
};

}  // namespace bili
