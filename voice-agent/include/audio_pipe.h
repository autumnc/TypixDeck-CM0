#pragma once

#include "linux_audio.h"

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace va {

// 这块 UAC 声卡只认 48k/立体声,小智那条链路要 16k 单声道。两个方向的转换都在这儿。
constexpr int kUacRate = 48000;
constexpr int kVoiceRate = 16000;
constexpr int kDecim = kUacRate / kVoiceRate;
// 软件增益。TypixDeck 固件把麦克风 PGA 开到 24dB,比 ESP32 版低 13.5dB,补一部分回来。
// 2026-09-28:3.0 → 6.0。降混改相减之后电平是够的(rms −33dBFS),但送百度偏轻 ——
// 它的前端 AGC 在 −20~−12dBFS 上工作最好,这里把 rms 抬到 −27 上下。峰值仍只到 1/3,
// 离削顶还远。注意这**不**改善信噪比(信号噪声一起放大),要提信噪比得动固件 PGA。
constexpr double kMicGain = 6.0;

// 48k 立体声 → 16k 单声道:(L−R)/2 降混 → 3 点滑动平均抗混叠 → 每 3 个取 1 个。
// 是**减**不是加,理由见 append() 里的注释(两路反相,相加会抵消语音)。
// h0/h1 是跨块留的降混历史,idx 是全局样本序号保证抽取相位连续 —— 按块调用时
// 块边界上才不会豁口子或跳相位。
class Downmixer {
public:
    void append(const int16_t *frames, size_t nframes, std::vector<int16_t> &out);

private:
    int16_t h0_ = 0, h1_ = 0;
    size_t idx_ = 0;
};

// 边收边放。小智的下行语音是一帧一帧来的(每帧 60ms),攒齐整段再放的话用户要干等
// LLM 加整段 TTS 合成,实测第一声要等到松手后十几秒 —— 久到人以为没反应了。这个类
// 把解码出来的 PCM 立刻重采样到 48k 立体声写声卡:第一帧写完喇叭就出声,后面的边到
// 边放。
//
// 采样率和 16k 不同(服务器下行常见 24k),所以不按固定倍数升采样,而是按 step 做
// 任意比率的线性插值,相位跨块留着 —— 不然每帧边界都会有一点咔哒。
class Speaker {
public:
    // 送一块单声道 PCM。rate 是它的采样率。声卡打不开返回 false(独占:打字音/音乐
    // app 刚收摊时可能还占着)。
    bool write(const int16_t *mono, size_t n, int rate);
    // 尾巴补一小段静音再关声卡。返回这一轮到底出过声没有(它之后 frames_played() 才有
    // 意义 —— 写完就清,下一次开声卡时重新计)。
    bool finish();
    bool is_open() const { return pcm_.is_open(); }
    // 这一轮已经写出去的输出帧数(48k)。除以 kUacRate 就是放了多久。
    long frames_played() const { return frames_; }

private:
    AlsaPcm pcm_;
    double pos_ = 0.0;  // 重采样相位,单位是输入样本,跨块保留
    int rate_ = 0;
    long frames_ = 0;   // 已经写出去的输出帧数
    std::vector<int16_t> out_;
};

// 麦克风。open() 会对 EBUSY 退避重试:打字音和音乐 app 用的是同一台声卡,刚放完那会儿
// 我们打不开,撞上一次就报错会把整个功能废掉。
class Mic {
public:
    bool open(int retries = 20, int retry_ms = 100);
    void close();
    bool is_open() const { return pcm_.is_open(); }
    // 读一块交错立体声。返回帧数,<0 是 -errno。
    long read_frames(int16_t *buf, size_t max_frames);

private:
    AlsaPcm pcm_;
};

// 提示音。「嘟」一声表示开始听/结束听 —— 这台机器没有屏幕反馈可给,声音就是反馈。
bool beep(double freq_hz, int ms);

// 整台机器只有一台麦克风,而 daemon 里有两条路会去开它:长按空格叫小智(keywatch 那条),
// 和 app 发来的听写(socket 那条)。路由已经保证同一时刻只会走一条,这把锁是兜底的
// ——真要撞上,try_lock() 失败的那一方报「麦克风忙」,而不是两家各录半句。
// 用法:开麦之前拿到,close() 之后再放(见 dictation.cpp / main.cpp)。
std::mutex &mic_mutex();

}  // namespace va
