#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <sys/types.h>
#include <thread>
#include <vector>

#include "linux_audio.h"
#include "timeline.h"

// 播放源。url 是 Emby/Jellyfin 的渐进式 stream.ts,或者本地文件路径(SMB 挂载后的
// 目录)。local 决定用不用 -ss 定位、要不要 ffprobe 去问时长/音轨。
struct PlaybackSource {
    std::string url;
    bool local = false;
    int64_t start = 0;     // Emby ticks
    int64_t duration = 0;  // ≤0 表示未知(start() 对本地文件会自己 ffprobe 补上)
};

// 拼 ffmpeg 命令行。抽成公开函数是为了本机冒烟能跑到「真正会执行的那条」,而不是
// 另一半抄的副本。
//
// audio=false 时不带音频输出 —— 源里没有音轨的话 ffmpeg 会因为「这个输出一个流都
// 没有」直接报错。hardware_decode=true 时用设备的 h264_v4l2m2m 硬解。
std::vector<std::string> player_command(const PlaybackSource &source, bool hardware_decode,
                                        bool audio);

// 用 ffprobe 问本地文件。取不到就返回 0 / true(当作有音轨,让 ffmpeg 自己报)。
int64_t media_duration(const std::string &path);
bool media_has_audio(const std::string &path);

// 本地文件的同目录同名字幕,返回可直接喂 subtitles::vtt() 的正文;没有就返回空串。
// 先找 .vtt 再找 .srt(两种大小写都试)。SRT 不需要转换:subtitles::vtt() 的时间戳
// 解析本来就把 ',' 当 '.' 收,而 SRT 的序号行在它眼里只是「cue 之前的一行」,会丢掉。
std::string local_subtitle(const std::string &media_path);

// 外部 ffmpeg 子进程 + 三条管道。一个 ffmpeg、两个输出,靠背压做到音视频同步:
//
//   fd1  yuv4mpegpipe  → 视频线程 → 只留最新一帧(合成跟不上就丢帧)
//   fd3  s16le 48k     → 音频线程 → AlsaPcm 阻塞写 ← 整条管线的节拍器
//   fd2  -progress     → 主循环 → PlaybackTimeline
//
// ALSA 按实时速率排空,ffmpeg 写不动音频就停下,视频也跟着停 —— 不用自己算同步。
// 视频另开一条线程是因为它必须被及时抽干:视频管道一堵,ffmpeg 连音频都写不出去,
// 声音就断了。合成留在主循环做,慢就丢帧。
//
// 上游(C1 Max)是 MPlayer slave 协议 + LD_PRELOAD 钩厂商 FFmpeg 取 YUV,那条链路在
// TypixDeck 上不存在;有意偏离见计划书。
class Player {
public:
    Player() = default;
    ~Player();
    Player(const Player &) = delete;
    Player &operator=(const Player &) = delete;

    // 起播(会先停掉上一路)。返回空串表示已经在放,否则是给界面看的失败原因。
    std::string start(const PlaybackSource &source);
    void stop();
    bool playing() const { return pid_ > 0; }

    void set_paused(bool paused);
    bool paused() const { return paused_.load(); }

    // 本地文件的跳转:带新的 -ss 重启 ffmpeg。Emby 的跳转由界面重新取 URL 再 start()。
    std::string seek(int64_t ticks);

    // 主循环每次调一次。返回 true 表示手上多了一帧新的(该重画了)。
    bool tick();
    // tick() 换出来的最新一帧(0xffRRGGBB)。指针在下次 tick() 之前有效。
    bool frame(const uint32_t **pixels, int *width, int *height, int *aspect_n,
               int *aspect_d) const;

    int64_t position() const { return position_; }         // Emby ticks
    bool have_position() const { return have_position_; }  // false = 还在缓冲,别报进度
    int64_t duration() const { return duration_; }
    bool ended() const { return ended_; }
    const std::string &error() const { return error_; }
    uint64_t frames() const { return frames_.load(); }

    // 软件增益,0..100。设备的总音量在 linux_volume 那条路上(顶排键 +Ctrl),这里是
    // 播放器自己的一份。
    void set_volume(int percent);
    int volume() const { return volume_.load(); }

private:
    void launch(const PlaybackSource &source, bool hardware_decode, bool audio);
    bool relaunch_software();
    void video_loop();
    void audio_loop();
    void drain_progress();
    void handle_progress_line(const std::string &line);
    void close_pipes();
    void interruptible_sleep(std::chrono::steady_clock::duration duration);
    void set_thread_error(const std::string &message);
    std::string thread_error();

    PlaybackSource source_;
    bool has_audio_ = true;
    bool hardware_decode_ = false;
    bool software_retried_ = false;
    int64_t duration_ = 0;

    pid_t pid_ = -1;
    int child_status_ = 0;
    int video_fd_ = -1, audio_fd_ = -1, progress_fd_ = -1;
    bool launched_ = false;

    std::thread video_thread_, audio_thread_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> video_done_{true}, audio_done_{true};
    std::atomic<bool> paused_{false};
    std::atomic<bool> fresh_{false};
    std::atomic<uint64_t> frames_{0};
    std::atomic<int> volume_{100};

    // 视频线程写 shared_,主循环 tick() 把它 swap 进 front_。换的是 vector 的指针,
    // 不是像素 —— 一帧 1024x576 有 2.3MB,按帧拷贝在 24fps 下就是 55MB/s 的白功。
    mutable std::mutex frame_mutex_;
    std::vector<uint32_t> shared_, front_;
    int shared_w_ = 0, shared_h_ = 0, shared_an_ = 1, shared_ad_ = 1;
    int front_w_ = 0, front_h_ = 0, front_an_ = 1, front_ad_ = 1;
    bool front_ok_ = false;

    std::mutex error_mutex_;
    std::string thread_error_;
    std::string progress_buffer_, log_tail_, error_;
    bool progress_end_ = false;
    bool ended_ = false;

    PlaybackTimeline timeline_;
    int64_t position_ = 0;
    bool have_position_ = false;

    // 没有音轨时(ALSA 那个节拍器不在)按帧率自己配速,否则 ffmpeg 会全速吐完。
    std::chrono::steady_clock::time_point pace_start_;
    std::mutex wait_mutex_;
    std::condition_variable wait_cv_;

    AlsaPcm pcm_;
};
