#include "audio_pipe.h"

#include "log.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <unistd.h>

namespace va {

namespace {

int64_t mono_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::mutex g_mic_mu;

}  // namespace

std::mutex &mic_mutex() { return g_mic_mu; }

void Downmixer::append(const int16_t *frames, size_t nframes, std::vector<int16_t> &out) {
    for (size_t i = 0; i < nframes; i++) {
        // 减,不是加:这块 UAC 声卡的两路是同一个信号的反相两份(实测相关系数 -0.96,
        // 连静音下也是 -0.94),相加会把语音抵消掉约 22 dB。改成减之后信号才"叠起来"。
        const int m = ((int)frames[i * 2] - (int)frames[i * 2 + 1]) / 2;
        const int avg = ((int)h1_ + (int)h0_ + m) / 3;
        h1_ = h0_;
        h0_ = (int16_t)m;
        if ((idx_++ % kDecim) != 0) continue;
        int v = (int)lround(avg * kMicGain);
        if (v > 32767) v = 32767;
        if (v < -32768) v = -32768;
        out.push_back((int16_t)v);
    }
}

// ── 麦克风 ──────────────────────────────────────────────────────────────────
bool Mic::open(int retries, int retry_ms) {
    const std::string path = alsa_uac_pcm(0, false);
    for (int i = 0; i < retries; i++) {
        if (pcm_.open(path.c_str(), false, kUacRate, 2)) return true;
        usleep((useconds_t)retry_ms * 1000);
    }
    return false;
}

void Mic::close() { pcm_.close(); }

long Mic::read_frames(int16_t *buf, size_t max_frames) {
    long n = pcm_.read(buf, max_frames * 2 * sizeof(int16_t));
    if (n < 0) return n;
    return n / (long)(2 * sizeof(int16_t));
}

// ── 放音 ────────────────────────────────────────────────────────────────────
namespace {

bool play_stereo(const std::vector<int16_t> &interleaved) {
    const std::string path = alsa_uac_pcm(0, true);
    AlsaPcm pcm;
    // 这台卡放音也是独占的:打字音/音乐 app 刚收摊时打不开,退避等它让出来。
    bool opened = false;
    for (int i = 0; i < 20; i++) {
        if (pcm.open(path.c_str(), true, kUacRate, 2)) {
            opened = true;
            break;
        }
        usleep(100000);
    }
    if (!opened) return false;
    const char *p = (const char *)interleaved.data();
    size_t left = interleaved.size() * sizeof(int16_t);
    while (left > 0) {
        long n = pcm.write(p, left);
        if (n <= 0) break;
        p += n;
        left -= (size_t)n;
    }
    // **close() 之前必须 drain**(2026-09-26 修,和 Speaker::finish() 同一个道理):
    // 提示音才 70~160ms,整批一次就压进硬件队列了,write 立刻返回 —— 接着 AlsaPcm 析构
    // 走的是内核 DROP,排队没放完的那些直接扔掉。不 drain 的话响的只是已经飞出去的那一点。
    // 这里最多等一个提示音的长度(队列里就这么多),不会真吊住。
    const int64_t t_drain = mono_ms();
    pcm.drain();
    log_msg("提示音 drain 等了 %lld ms", (long long)(mono_ms() - t_drain));
    pcm.close();
    return true;
}

}  // namespace

bool Speaker::write(const int16_t *mono, size_t n, int rate) {
    if (n == 0 || rate <= 0) return true;

    if (!pcm_.is_open()) {
        const std::string path = alsa_uac_pcm(0, true);
        bool opened = false;
        for (int i = 0; i < 20; i++) {
            if (pcm_.open(path.c_str(), true, kUacRate, 2)) {
                opened = true;
                break;
            }
            usleep(100000);
        }
        if (!opened) return false;
        rate_ = rate;
        pos_ = 0.0;
        frames_ = 0;  // 开声卡 = 新一轮,计数从头来
    } else if (rate != rate_) {
        // 会话中途换了采样率(TTS 报的格式变了)。相位重来,听感上是一次极短的咯噔,
        // 比整段按错的比率放出去强。
        rate_ = rate;
        pos_ = 0.0;
    }

    out_.clear();
    out_.reserve((size_t)((double)n * kUacRate / rate) * 2 + 8);
    const double step = (double)rate / (double)kUacRate;
    double pos = pos_ < 0.0 ? 0.0 : pos_;
    while (pos < (double)(n - 1)) {
        const double fi = floor(pos);
        const size_t i = (size_t)fi;
        const double fr = pos - fi;
        double v = (double)mono[i] + ((double)mono[i + 1] - (double)mono[i]) * fr;
        int x = (int)lround(v);
        if (x > 32767) x = 32767;
        if (x < -32768) x = -32768;
        out_.push_back((int16_t)x);
        out_.push_back((int16_t)x);  // 左右一样
        pos += step;
    }
    pos_ = pos - (double)n;

    if (out_.empty()) return true;
    const char *p = (const char *)out_.data();
    size_t left = out_.size() * sizeof(int16_t);
    while (left > 0) {
        const long w = pcm_.write(p, left);
        if (w <= 0) return false;
        p += w;
        left -= (size_t)w;
    }
    frames_ += (long)(out_.size() / 2);
    return true;
}

bool Speaker::finish() {
    // frames_ 留着不给调用方读完了再说 —— 它同时也是「这一轮出过声没有」的答案,
    // 下一次 write() 开声卡时才清零。
    const bool spoke = frames_ > 0;
    if (!pcm_.is_open()) return spoke;
    // 尾巴上留一小段静音:UAC 的最后一个 period 不等推送完就关掉会啃掉收尾的音。
    out_.assign((size_t)kUacRate / 10 * 2, 0);
    const char *p = (const char *)out_.data();
    size_t left = out_.size() * sizeof(int16_t);
    while (left > 0) {
        const long w = pcm_.write(p, left);
        if (w <= 0) break;
        p += w;
        left -= (size_t)w;
    }
    out_.clear();
    // **close() 之前必须 drain**(2026-09-26 修):close 走的是内核 DROP,声卡里排队
    // 还没放完的那点直接扔掉 —— tts stop 一到我们就收摊,而那时候音频正是刚推完、
    // 还有最多一个 ALSA 缓冲(1s)压在硬件队列里,丢的就是回复的尾巴(12:54 那轮估
    // 丢了约 0.3s)。走静默判据的轮次本来就有 3s 余量,感觉不到,但发 stop 的轮次会。
    //
    // 耗时照实记下来:这个毫秒数就是「差一点被扔掉的那段尾巴有多长」。一直是 0 说明
    // 队列本来就空了(drain 没白加,但也别指望它修了什么)。
    const int64_t t_drain = mono_ms();
    pcm_.drain();
    log_msg("drain 收尾等了 %lld ms", (long long)(mono_ms() - t_drain));
    pcm_.close();
    return spoke;
}

bool beep(double freq_hz, int ms) {
    const int total = kUacRate * ms / 1000;
    std::vector<int16_t> out;
    out.reserve((size_t)total * 2);
    const int fade = kUacRate / 200;  // 5ms
    for (int i = 0; i < total; i++) {
        double env = 1.0;
        if (i < fade) env = (double)i / fade;
        else if (i > total - fade) env = (double)(total - i) / fade;
        const double s = sin(2.0 * M_PI * freq_hz * i / kUacRate) * env * 0.3;
        const int16_t v = (int16_t)(s * 32767.0);
        out.push_back(v);
        out.push_back(v);
    }
    return play_stereo(out);
}

}  // namespace va
