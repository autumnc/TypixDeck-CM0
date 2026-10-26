#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// ffmpeg 子进程放视频。所有解码都在子进程里,这边只是从管道里收 RGB565 的整帧。
//
// 为什么不用 libav*:静态链 ffmpeg 会把产物撑到几十 MB,而且 A53 上有没有硬件
// 解码走 libav 都一个样;命令行反而把「选什么解码器、怎么缩放」这些事交给了一个
// 已经调好的程序。代价是每次 seek 要重启子进程(几百毫秒),接受。
//
// -re 让 ffmpeg 按片子本身的帧率往外吐,所以我们不用自己算节拍:管道那头就是
// 实时速度。读线程停下不读 → 管道写满 → ffmpeg 自己阻塞,暂停不需要发信号。
class VideoPlayer {
public:
    VideoPlayer() = default;
    ~VideoPlayer();
    VideoPlayer(const VideoPlayer &) = delete;
    VideoPlayer &operator=(const VideoPlayer &) = delete;

    // 打开并起播。输出按 max_w/max_h 等比缩到框内 —— A53 软解 720p 只有十几帧,
    // 缩到屏幕尺寸之后才能跟上。
    bool open(const std::string &path, int max_w, int max_h, std::string &err);
    void close();
    bool is_open() const { return fd_ >= 0 && pid_ > 0; }

    int width() const { return w_; }
    int height() const { return h_; }
    double duration() const { return duration_; }
    double position() const;

    bool paused() const { return paused_.load(); }
    void set_paused(bool on);
    void toggle_paused() { set_paused(!paused_.load()); }
    bool at_end() const;

    // 跳到绝对秒数。内部是「杀掉重开」,所以要给界面一个「正在跳」的观感。
    bool seek(double sec);

    // 有新帧就拷进 dst(至少 w*h 个 uint16),返回 true。dst 一般是 lv_canvas 的缓冲。
    bool take_frame(uint16_t *dst);

private:
    bool spawn(double start_sec);
    void reader_loop();
    void stop_child();

    std::string path_;
    int w_ = 0;
    int h_ = 0;
    double duration_ = 0;
    double fps_ = 25.0;
    double base_sec_ = 0;

    int fd_ = -1;
    int pid_ = -1;
    std::thread thread_;

    // 帧缓冲:只有一个槽,配上 ready 标志。读线程只在 !ready 时才动它,界面只在
    // ready 时才拷出来,两边不会碰同一份内存。这不是性能问题 —— -re 让 ffmpeg 按
    // 实时速度吐帧,预留更多槽位只是让内存白白多占几 MB。界面慢下来时读线程停在
    // 条件变量上,管道写满,ffmpeg 自己阻塞,等于天然的背压。
    mutable std::mutex mu_;
    std::condition_variable cv_space_;   // 槽空了,读线程可以继续
    std::vector<uint16_t> frame_;
    bool ready_ = false;
    uint64_t frames_ = 0;
    bool eof_ = false;
    std::atomic<bool> paused_ {false};
    std::atomic<bool> quit_ {false};
};
