#pragma once

#include <cstdint>
#include <string>

// 解码线程报上来的事件。和 Go 版 player.Events() 的 PlayerEvent 一一对应,
// 用一条单槽队列交接给主线程。
struct PlayerEvent {
    enum Kind { Duration, Progress, Completed, Failed };
    Kind kind = Progress;
    // 属于哪一次播放。和 state.active_gen 对不上就丢掉 —— 换歌时上一首的回调
    // 可能还在飞。
    uint64_t generation = 0;
    int duration_ms = 0;
    int position_ms = 0;
    std::string error;
};

// 音频输出。
namespace player {

// 放一首已经在盘上的文件(本地曲库、缓存命中)。拿到文件头(采样率/时长)就返回,
// 不等整首歌。start_ms > 0 时从那个位置起播(后台播放交回来时用),失败原因写进 err。
bool play(const std::string &path, std::string &err, int start_ms = 0);

// 放一首远程歌:缓存里有就当成上面那条路直接放;没有就一边下一边解码 —— 收到的
// 字节同时落盘进播放缓存,下完改名,下次重播直接命中。
//
// 「够解码一批帧」就出声,不等整首下完。失败原因写进 err(同步失败);下载中途断掉
// 这类异步失败走 PlayerEvent::Failed。start_ms 含义同 play()。
bool play_stream(const std::string &url, int64_t song_id, int quality_br, std::string &err,
                 int start_ms = 0);

bool pause_toggle(std::string &err);
void stop();

bool playing();

// 解码速度跟不上下载速度,正在等网络。主线程拿去显示「缓冲中...」。
bool buffering();

// 每次 play()/play_stream() 递增。用来丢掉属于上一首的迟到事件 —— 换歌时进度回调
// 可能还在飞。
uint64_t generation();

// 非阻塞取一个事件。没有就返回 false。
bool poll(PlayerEvent &out);

// 软件增益,0..100。设备没有 mixer 控件,音量只能在解码之后乘。
bool set_volume(int percent);

// 生效的 EQ 级联(ffmpeg 那串 equalizer=...,逗号分隔)。空串 = 关闭。
void set_eq_filter(const std::string &filter);

// 远程音频落盘到哪儿。必须在第一次 play_stream 之前设好(app_create 里设)。
void set_cache_dir(const std::string &dir);

}  // namespace player
