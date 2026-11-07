#include "player.h"

#include "audio_stream.h"
#include "http.h"
#include "linux_audio.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

// 输出格式钉死 48k/S16_LE/立体声:板载 UAC 只认这一档,小尾巴也认,所有解码结果
// 都得先重采样到这个采样率。
namespace {

constexpr int kOutRate = 48000;
constexpr int kOutChannels = 2;
// ALSA 环缓冲。太小会频繁 xrun,太大则换歌/暂停不跟手。200ms 是这两头的折中。
constexpr int kBufferMs = 200;
// 一次从解码器拉的帧数(源采样率、源声道数)。约 4096 帧 ≈ 90ms,够喂满环。
constexpr size_t kChunkFrames = 4096;
// 进度上报间隔。原版是靠解析 ffplay 的 -stats 输出,也是这个量级。
constexpr uint32_t kProgressMs = 250;
// 事件队列上限。进度事件满了就丢最旧的,终态事件(完成/失败)挤掉队头也要塞进去。
constexpr size_t kEventLimit = 64;
// 自己写一份 pi。glibc 的 M_PI 在严格 ANSI 模式下(CMAKE_CXX_EXTENSIONS 关掉时
// 就是 -std=c++17)不定义,取决于构建选项的常量不值得赌。
constexpr double kPi = 3.14159265358979323846;

uint32_t now_ms() {
    return (uint32_t)std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// ── 双二阶 RBJ peaking ──────────────────────────────────────────────────────
// 直接对应 ffmpeg 的 equalizer=f=<Hz>:t=q:w=<Q>:g=<dB>。预设表里的 w 就是 Q
// (t=q 时 ffmpeg 把 width_type 解释成 Q),所以 alpha = sin(w0)/(2Q)。
struct Biquad {
    double b0 = 1.0, b1 = 0.0, b2 = 0.0, a1 = 0.0, a2 = 0.0;
    // 转置直接 II 型:每个声道两格状态,浮点累积不让增益跳变爆音。
    double s1[2] = {0.0, 0.0};
    double s2[2] = {0.0, 0.0};

    void set_peaking(double rate, double freq, double q, double gain_db) {
        const double A = std::pow(10.0, gain_db / 40.0);
        const double w0 = 2.0 * kPi * freq / rate;
        const double cw = std::cos(w0);
        const double sw = std::sin(w0);
        const double alpha = sw / (2.0 * q);
        const double a0 = 1.0 + alpha / A;
        b0 = (1.0 + alpha * A) / a0;
        b1 = (-2.0 * cw) / a0;
        b2 = (1.0 - alpha * A) / a0;
        a1 = (-2.0 * cw) / a0;
        a2 = (1.0 - alpha / A) / a0;
    }

    // 原地过一遍交错立体声。增益级联会推过 S16 的界,出口夹住而不是回绕 ——
    // 回绕听起来是爆裂声。
    void run(short *frames, size_t count) {
        for(size_t i = 0; i < count; i++) {
            for(int c = 0; c < kOutChannels; c++) {
                const double x = (double)frames[2 * i + c];
                const double y = b0 * x + s1[c];
                s1[c] = b1 * x - a1 * y + s2[c];
                s2[c] = b2 * x - a2 * y;
                const long v = std::lrint(y);
                frames[2 * i + c] = (short)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
            }
        }
    }
};

std::vector<std::string> split_on(const std::string &text, const char *seps) {
    std::vector<std::string> parts;
    size_t begin = 0;
    while(begin <= text.size()) {
        const size_t end = text.find_first_of(seps, begin);
        const size_t stop = end == std::string::npos ? text.size() : end;
        if(stop > begin) parts.push_back(text.substr(begin, stop - begin));
        if(end == std::string::npos) break;
        begin = end + 1;
    }
    return parts;
}

// "equalizer=f=80:t=q:w=1:g=5,equalizer=f=160:t=q:w=1:g=3" → 两级 biquad。
// 按 ':'、'=' 一起切,得到的是一串 键,值,键,值 —— 这样 "equalizer=f=80" 里的
// 插件名和 "f=80" 不用分开处理,统一按「隔一个取一对」读。
std::vector<Biquad> build_eq(const std::string &filter, double rate) {
    std::vector<Biquad> chain;
    for(const std::string &clause : split_on(filter, ",")) {
        const std::vector<std::string> parts = split_on(clause, ":=");
        double freq = 0.0, q = 1.0, gain_db = 0.0;
        std::string type;
        for(size_t i = 0; i + 1 < parts.size(); i += 2) {
            const std::string &key = parts[i];
            if(key.size() != 1) continue;  // 插件名,跳过
            const double value = atof(parts[i + 1].c_str());
            if(key == "f") freq = value;
            else if(key == "w") q = value;
            else if(key == "g") gain_db = value;
            else if(key == "t") type = parts[i + 1];
        }
        // 预设表只用 t=q(peaking)。别的类型(shelf 之类)没实现,宁可少一级也别
        // 拿错的曲线糊上去。
        if(!type.empty() && type != "q") continue;
        if(freq <= 0.0 || q <= 0.0) continue;
        if(freq >= rate / 2.0) continue;  // 高于奈奎斯特,算出来是垃圾
        Biquad biquad;
        biquad.set_peaking(rate, freq, q, gain_db);
        chain.push_back(biquad);
    }
    return chain;
}

// ── 重采样 ─────────────────────────────────────────────────────────────────
// 线性插值,44.1k → 48k。相位累加器跨块保留,所以接缝处不会有咔哒声。
//
// 每块把输入看成 buf = [上一块最后两帧, 本块...],在 buf 上按 t、t+step... 取值,
// 取到 t <= frames 为止;然后把坐标系平移 frames,进位两个尾帧继续用。首块没有
// 「上一块」,就用本块第一帧顶着。
class Resampler {
public:
    void reset(int src_rate) {
        step_ = (double)src_rate / (double)kOutRate;
        t_ = 2.0;
        primed_ = false;
    }

    // src 是源采样率的交错立体声;输出追加到 out(48k 交错立体声)。
    void process(const short *src, size_t frames, std::vector<short> &out) {
        // 少于两帧凑不出「上一块的两个尾帧」这个不变量,直接丢掉 —— 只可能出现在
        // 文件最末尾,听不出来。
        if(frames < 2) return;
        if(!primed_) {
            carry_[0] = src[0];
            carry_[1] = src[1];
            primed_ = true;
        }
        const size_t n = frames;
        buf_.resize((n + 2) * kOutChannels);
        buf_[0] = carry_[0];
        buf_[1] = carry_[1];
        memcpy(buf_.data() + 2, src, n * kOutChannels * sizeof(short));

        while(t_ <= (double)n) {
            const size_t i = (size_t)t_;
            const double frac = t_ - (double)i;
            for(int c = 0; c < kOutChannels; c++) {
                const double a = (double)buf_[2 * i + c];
                const double b = (double)buf_[2 * (i + 1) + c];
                const long v = std::lrint(a + (b - a) * frac);
                out.push_back((short)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v)));
            }
            t_ += step_;
        }

        carry_[0] = buf_[2 * n];
        carry_[1] = buf_[2 * n + 1];
        t_ -= (double)n;
    }

private:
    std::vector<short> buf_;
    short carry_[2] = {0, 0};
    double step_ = 1.0;
    double t_ = 2.0;
    bool primed_ = false;
};

// ── 播放线程 ───────────────────────────────────────────────────────────────

// 本地文件播放只有解码线程;流式播放再多一条下载线程。两条线程的分工:
//   下载线程 —— http_stream_get 把字节写进 StreamFile,下完改名进缓存。
//   解码线程 —— 从 StreamFile 读字节解码喂 ALSA,读不到就等(于是就是「缓冲中」)。
// 两者唯一的联系是那个 StreamFile:谁都不直接叫醒对方。
struct Run {
    std::thread thread;
    std::atomic<bool> stop{false};
    std::atomic<bool> paused{false};
    std::mutex pause_mutex;
    std::condition_variable pause_cv;
    uint64_t generation = 0;

    // ── 只有流式播放会填下面这些 ──
    std::thread download;
    // 让下载线程停。换歌时置位:下一个收到的块就让 http_stream_get 收摊。
    std::atomic<bool> cancel{false};
    // 下载线程已经收完尾(不管成没成)。stop() 等它,好让解码线程被 fail()/finish()
    // 唤醒而不是干等网络。
    std::atomic<bool> download_done{false};
    std::mutex done_mutex;
    std::condition_variable done_cv;
    // 踹卡在 recv 里的连接要用原 URL 找回那个 client。
    std::string url;
};

std::mutex g_mutex;
std::unique_ptr<Run> g_run;
std::deque<PlayerEvent> g_events;
uint64_t g_next_gen = 0;

// 解码线程写、主线程读,所以是个原子量而不是塞进 Run —— Run 会被 stop() 搬走,
// 而「缓冲中」在换歌的瞬间也该是关的。
std::atomic<bool> g_buffering{false};

// 解码线程每块读一次;主线程改(用户换预设)时用 generation 判断要不要重搭,
// 免得每块都重建 biquad 链而把滤波器状态清零。
std::mutex g_filter_mutex;
std::string g_filter;
uint64_t g_filter_gen = 0;

std::atomic<int> g_volume{60};
// 这一轮播放走的是不是外接小尾巴,打开设备时定下、整轮不变。小尾巴的输出电平
// 交给它的硬件音量控件,软件增益就不再叠一层(否则同一个百分比会衰减两次)。
std::atomic<bool> g_usb_dac_out{false};
// 只在 g_usb_dac_out 为真时有意义;open_output 和 set_volume 都在 app 主线程上,
// 解码线程不碰它。
std::string g_dac_pcm;
std::mutex g_cache_mutex;
std::string g_cache_dir;

void post_event(const PlayerEvent &event) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if(g_events.size() >= kEventLimit) {
        // 进度是「最新值有意义」的事件,满了直接丢;终态事件丢队头也得挤进去,
        // 否则界面会一直卡在「正在播放」。
        if(event.kind == PlayerEvent::Progress) return;
        g_events.pop_front();
    }
    g_events.push_back(event);
}

// 音量 0..100 映射成增益。用平方而不是线性:线性在低音量段几乎听不出区别
// (人耳是对数的),平方后 50 听起来才像「一半」。
double volume_gain(int percent) {
    const double unit = (double)percent / 100.0;
    return unit * unit;
}

void write_all(AlsaPcm &pcm, const short *samples, size_t count) {
    const char *bytes = (const char *)samples;
    size_t total = count * sizeof(short);
    size_t done = 0;
    while(done < total) {
        const long written = pcm.write(bytes + done, total - done);
        if(written <= 0) break;
        done += (size_t)written;
    }
}

// 插着 USB 小尾巴就从小尾巴出声,没插(或者小尾巴打不开,比如插的是个只有录音的
// 声卡)就退回板载 UAC。在调用线程上开:开不出来是同步失败,调用方要立刻看到。
std::unique_ptr<AlsaPcm> open_output(std::string &err) {
    auto pcm = std::make_unique<AlsaPcm>();
    const std::string dac = alsa_usb_dac_pcm(0);
    if(!dac.empty() && pcm->open(dac.c_str(), true, kOutRate, kOutChannels, kBufferMs)) {
        g_dac_pcm = dac;
        g_usb_dac_out = true;
        // 开流之前先把硬件音量摆到当前档,别用上一次留下的电平放第一声。
        alsa_hw_volume_set(g_dac_pcm, g_volume.load());
        return pcm;
    }
    g_usb_dac_out = false;
    if(!pcm->open(alsa_uac_pcm(0, true).c_str(), true, kOutRate, kOutChannels, kBufferMs)) {
        err = "打开音频设备失败";
        return nullptr;
    }
    return pcm;
}

// 「缓冲中」点亮后要连着这么多次读都没等过网络才熄。一次读大概 4096 帧(90ms),
// 不迟滞的话这个标志会跟着 16KB 分块的节奏一亮一灭。
constexpr int kAheadReads = 3;

void decode_loop(Run *run, std::unique_ptr<audio::Decoder> decoder, std::unique_ptr<AlsaPcm> pcm,
                 uint64_t generation, audio::StreamFile *stream, int start_ms) {
    const int src_channels = decoder->channels();
    const int src_rate = decoder->rate();
    // 流式的总帧数一律是 0(不知道),所以后面失败判据不能靠它。
    const int64_t total_frames = decoder->total_frames();

    // 从 start_ms 处起播:能真跳就别解。跳不过去(流式 mp3、没有索引的文件)就逐块
    // 解码丢弃 —— 只算到源采样率的帧数,不走重采样/EQ/音量,比「放一遍再静音」便宜。
    const int64_t skip_src = start_ms > 0 ? (int64_t)start_ms * src_rate / 1000 : 0;
    int64_t skipped_src = 0;
    if(skip_src > 0 && decoder->seek_to_frame(skip_src)) skipped_src = skip_src;

    Resampler resampler;
    resampler.reset(src_rate);

    std::vector<short> raw((size_t)kChunkFrames * (size_t)src_channels);
    std::vector<short> stereo((size_t)kChunkFrames * kOutChannels);
    std::vector<short> out;
    out.reserve((size_t)kChunkFrames * kOutChannels * 2);

    std::vector<Biquad> eq;
    uint64_t eq_gen = (uint64_t)-1;
    int64_t played_frames = 0;
    uint32_t last_progress = now_ms();
    bool failed = false;
    std::string fail_error;
    int ahead_reads = 0;

    while(!run->stop.load()) {
        if(run->paused.load()) {
            std::unique_lock<std::mutex> lock(run->pause_mutex);
            run->pause_cv.wait(lock, [run] { return !run->paused.load() || run->stop.load(); });
            if(run->stop.load()) break;
        }

        {
            std::lock_guard<std::mutex> lock(g_filter_mutex);
            if(eq_gen != g_filter_gen) {
                eq_gen = g_filter_gen;
                eq = build_eq(g_filter, (double)kOutRate);
            }
        }

        size_t frames = decoder->read(raw.data(), kChunkFrames);

        // 读有没有等过网络,就是「缓冲中」的判据。刚起播时 ahead_reads 是 0,所以
        // 头一批数据到手之前它一直亮着 —— 那会儿确实在缓冲。
        if(stream != nullptr) {
            if(stream->take_waited()) {
                ahead_reads = 0;
            } else if(ahead_reads < kAheadReads) {
                ahead_reads++;
            }
            g_buffering = ahead_reads < kAheadReads;
        }

        if(frames == 0) break;

        if(skipped_src < skip_src) {
            const int64_t need = skip_src - skipped_src;
            const size_t drop = (int64_t)frames < need ? frames : (size_t)need;
            skipped_src += (int64_t)drop;
            if(drop == frames) continue;
            memmove(raw.data(), raw.data() + drop * (size_t)src_channels,
                    (frames - drop) * (size_t)src_channels * sizeof(short));
            frames -= drop;
        }

        // 源声道 → 立体声。单声道复制成两路,多声道只取前两路(网易云的音源不会
        // 超过两声道,这里只是别让异常文件把后面的活干崩)。
        for(size_t i = 0; i < frames; i++) {
            const short left = raw[i * (size_t)src_channels];
            const short right = src_channels >= 2 ? raw[i * (size_t)src_channels + 1] : left;
            stereo[2 * i] = left;
            stereo[2 * i + 1] = right;
        }

        out.clear();
        resampler.process(stereo.data(), frames, out);
        const size_t out_frames = out.size() / kOutChannels;
        if(out_frames == 0) continue;

        // 走小尾巴时音量由它的硬件控件负责(见 alsa_hw_volume_set/set_volume),
        // 软件这边不再衰减,否则两个音量会乘在一起。
        const double gain = g_usb_dac_out.load() ? 1.0 : volume_gain(g_volume.load());
        for(Biquad &biquad : eq) biquad.run(out.data(), out_frames);
        if(gain != 1.0) {
            for(short &value : out) {
                const long v = std::lrint((double)value * gain);
                value = (short)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
            }
        }

        write_all(*pcm, out.data(), out.size());
        played_frames += (int64_t)out_frames;

        const uint32_t now = now_ms();
        if(now - last_progress >= kProgressMs) {
            last_progress = now;
            PlayerEvent event;
            event.kind = PlayerEvent::Progress;
            event.generation = generation;
            event.position_ms = start_ms + (int)(played_frames * 1000 / kOutRate);
            post_event(event);
        }
    }

    // 读完 0 帧有两种原因:正常放完,或者中途出问题。分开判:
    //   • 流式:流的失败原因非空 = 下载断在中途(网络断了/写盘失败),报错跳下一首。
    //     不能拿 total_frames 当判据 —— 流式本来就没有总帧数,而且「歌比接口报的短」
    //     和「网络断在半路」是两回事。
    //   • 本地文件:解码器提前收摊(文件截断/损坏)和正常放完都返回 0 帧,总时长已知
    //     时按「放了多少」区分,不到九成当失败上报,别让界面假装放完了然后跳下一首。
    if(!run->stop.load()) {
        const std::string stream_error = stream != nullptr ? stream->error() : std::string();
        if(!stream_error.empty()) {
            failed = true;
            fail_error = stream_error;
        } else if(stream == nullptr && total_frames > 0 && src_rate > 0) {
            const int64_t remaining = total_frames > skipped_src ? total_frames - skipped_src : 0;
            const int64_t expect = remaining * kOutRate / src_rate;
            if(played_frames < expect * 9 / 10) {
                failed = true;
                fail_error = "音频数据不完整";
            }
        }
    }
    if(stream != nullptr) g_buffering = false;

    // 先把环里剩的放完再关。close() 里的 DROP 会直接扔掉缓冲,不等就是把每首歌
    // 的结尾切掉小半秒。
    if(!run->stop.load()) pcm->drain();
    pcm->close();

    if(run->stop.load()) return;  // 被 stop() 顶掉了,不发终态事件

    PlayerEvent event;
    event.generation = generation;
    if(failed) {
        event.kind = PlayerEvent::Failed;
        event.error = fail_error;
    } else {
        event.kind = PlayerEvent::Completed;
    }
    post_event(event);
}

}  // namespace

namespace player {

bool play(const std::string &path, std::string &err, int start_ms) {
    stop();

    std::unique_ptr<audio::Decoder> decoder = audio::make_file_decoder(path);
    if(!decoder) {
        err = "无法解码音频文件";
        return false;
    }

    // 音频设备在调用线程上开:开不出来是同步失败,调用方要立刻看到(而不是起个
    // 线程然后界面卡在「正在播放」上)。插着 USB 小尾巴就优先走小尾巴。
    auto pcm = open_output(err);
    if(!pcm) return false;

    const int rate = decoder->rate();
    const int64_t total_frames = decoder->total_frames();

    uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        generation = ++g_next_gen;
    }

    auto run = std::make_unique<Run>();
    run->generation = generation;
    Run *raw = run.get();
    run->thread = std::thread([raw, decoder = std::move(decoder), pcm = std::move(pcm),
                               generation, start_ms]() mutable {
        decode_loop(raw, std::move(decoder), std::move(pcm), generation, nullptr, start_ms);
    });
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_run = std::move(run);
    }

    g_buffering = false;  // 本地文件不会等网络
    if(total_frames > 0 && rate > 0) {
        PlayerEvent event;
        event.kind = PlayerEvent::Duration;
        event.generation = generation;
        event.duration_ms = (int)(total_frames * 1000 / rate);
        post_event(event);
    }
    return true;
}

namespace {

// ── 播放缓存的文件名 ────────────────────────────────────────────────────────

bool make_dirs(const std::string &path) {
    for(size_t i = 1; i <= path.size(); i++) {
        if(i < path.size() && path[i] != '/') continue;
        const std::string part = path.substr(0, i);
        if(mkdir(part.c_str(), 0755) != 0 && errno != EEXIST) return false;
    }
    return true;
}

bool file_has_bytes(const std::string &path) {
    struct stat st {};
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
}

std::string cache_stem(const std::string &dir, int64_t song_id, int quality_br) {
    return dir + "/" + std::to_string(song_id) + "_" + std::to_string(quality_br);
}

// 后缀由真实文件头决定,不是由音质档推的 —— 无损档点一首没有无损源的歌,CDN
// 是回 mp3 的;名字写死成 .flac 的话后面就挑错解码器了。
const char *sniff_suffix(const std::string &path) {
    FILE *file = fopen(path.c_str(), "rb");
    if(file == nullptr) return ".mp3";
    unsigned char head[4] = {0};
    const size_t n = fread(head, 1, sizeof head, file);
    fclose(file);
    if(n >= 4 && memcmp(head, "fLaC", 4) == 0) return ".flac";
    return ".mp3";
}

// 下载线程:把 URL 的字节灌进 stream(也就是那份播放缓存文件),下完改名进缓存。
// 它只管搬字节和收尾,不管解码 —— 那边慢了自己会等。
void download_loop(Run *run, std::shared_ptr<audio::StreamFile> stream, const std::string &part,
                   const std::string &stem, const std::string &url) {
    std::string error;
    const bool ok = http_stream_get(
        url, [&stream](const char *data, size_t length) { return stream->write(data, length); },
        &run->cancel, error);

    // 判据顺序有讲究:先看下载本身成没成。恰恰在收完的那一刻被换歌顶掉也是有的,
    // 那会儿 ok 已经为真、数据是齐的 —— 该进缓存还进缓存,别白下一遍。
    if(ok) {
        // 先落盘再改名:断电时不会留下一个改名成功、内容是空的缓存文件。
        if(stream->sync()) {
            const std::string target = stem + sniff_suffix(part);
            // 改不了名就算了 —— 可能是用户正在「清理缓存」把目录删了。声音已经放出来
            // 了,不该为这个把播放判失败,大不了下次重下。
            rename(part.c_str(), target.c_str());
        } else {
            // 没落住盘(磁盘满/I-O 错)说明这份文件不可信,别留在盘上当天后的缓存。
            // 读者从页缓存接着把剩下的读完就行 —— 已经放出来的声音不受影响。
            unlink(part.c_str());
        }
        stream->finish();
    } else if(run->cancel.load()) {
        // 被换歌顶掉了。半截缓存留着也没人认,删掉;那个 fd 还开着,解码线程要读到
        // 什么已经读到了。
        unlink(part.c_str());
        stream->fail("已取消");
    } else {
        unlink(part.c_str());
        stream->fail(error);
    }

    {
        std::lock_guard<std::mutex> lock(run->done_mutex);
        run->download_done = true;
    }
    run->done_cv.notify_all();
}

// 解码线程的流式入口:等头几个字节挑解码器,挑不出来就是异步失败。
void stream_decode_loop(Run *run, std::shared_ptr<audio::StreamFile> stream,
                        std::unique_ptr<AlsaPcm> pcm, uint64_t generation, int start_ms) {
    std::unique_ptr<audio::Decoder> decoder = audio::open_stream_decoder(stream);
    if(decoder == nullptr) {
        pcm->close();
        g_buffering = false;
        if(run->stop.load()) return;  // 被 stop() 顶掉了,不发终态事件
        const std::string reason = stream->error();
        PlayerEvent event;
        event.kind = PlayerEvent::Failed;
        event.generation = generation;
        event.error = reason.empty() ? "无法解码音频" : reason;
        post_event(event);
        return;
    }
    decode_loop(run, std::move(decoder), std::move(pcm), generation, stream.get(), start_ms);
}

}  // namespace

bool play_stream(const std::string &url, int64_t song_id, int quality_br, std::string &err,
                 int start_ms) {
    stop();

    if(url.empty()) {
        err = "播放链接为空";
        return false;
    }
    std::string dir;
    {
        std::lock_guard<std::mutex> lock(g_cache_mutex);
        dir = g_cache_dir;
    }
    if(dir.empty()) {
        err = "播放缓存目录未设置";
        return false;
    }

    // 后缀是上次下载时按文件头定的,这里两种都认。
    const std::string stem = cache_stem(dir, song_id, quality_br);
    for(const char *suffix : {".mp3", ".flac"}) {
        const std::string candidate = stem + suffix;
        if(file_has_bytes(candidate)) return play(candidate, err, start_ms);
    }

    if(!make_dirs(dir)) {
        err = "无法创建播放缓存目录";
        return false;
    }
    // 临时文件沿用下载目录那套 .netease-*.tmp 命名,「清理缓存」的扫描规则不用为
    // 播放缓存单独放宽。名字里没有后缀:内容是什么还在路上,下完按文件头嗅。
    const std::string part =
        dir + "/.netease-" + std::to_string(song_id) + "_" + std::to_string(quality_br) + ".tmp";
    auto stream = audio::StreamFile::create(part, err);
    if(!stream) return false;

    // 和 play() 一样,设备在调用线程上开 —— 开不出来是同步失败,用户要立刻看到。
    auto pcm = open_output(err);
    if(!pcm) {
        unlink(part.c_str());
        return false;
    }

    uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        generation = ++g_next_gen;
    }

    auto run = std::make_unique<Run>();
    run->generation = generation;
    run->url = url;
    Run *raw = run.get();
    run->download = std::thread(
        [raw, stream, part, stem, url] { download_loop(raw, stream, part, stem, url); });
    run->thread = std::thread([raw, stream, pcm = std::move(pcm), generation, start_ms]() mutable {
        stream_decode_loop(raw, std::move(stream), std::move(pcm), generation, start_ms);
    });
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_run = std::move(run);
    }

    // 时长不在这儿报:接口在 song_url 里已经给了,主线程起播时就填好了进度条。
    // 流式那边 total_frames() 是 0,报也报不出来。
    g_buffering = true;
    return true;
}

bool pause_toggle(std::string &err) {
    (void)err;
    std::lock_guard<std::mutex> lock(g_mutex);
    if(!g_run) return true;  // 没有在放的时候按暂停,原版也是当没出错处理
    const bool paused = !g_run->paused.load();
    g_run->paused = paused;
    if(!paused) g_run->pause_cv.notify_all();
    // 暂停期间解码线程不读了,上次读留下的「等过网络」就一直挂着 —— 不清掉的话
    // 底部会一直显示「缓冲中...」,而它其实只是被按了暂停。
    if(paused) g_buffering = false;
    return true;
}

void stop() {
    std::unique_ptr<Run> run;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if(!g_run) return;
        g_run->stop = true;
        g_run->paused = false;
        g_run->cancel = true;
        // 和 Go 版 detachAndStop 一样:主动停也要推进 generation,这样已经在飞
        // 的进度回调会被主线程按代丢掉。
        g_next_gen++;
        run = std::move(g_run);
    }
    g_buffering = false;
    run->pause_cv.notify_all();

    if(run->download.joinable()) {
        // 这里必须是「先收下载线程再收解码线程」,反过来会死锁:解码线程可能正卡在
        // StreamFile 的等待里,而只有下载线程收尾时的 fail()/finish() 能把它唤醒。
        //
        // 正常情况下载线程最多再收一块就看见 cancel(一个块 = 几十 KB,毫秒级),
        // 自己 fail() 掉并把读方叫醒。真卡在 recv 里(网络僵住)才需要踹那一脚 ——
        // 不踹就得等 20s 读超时,换歌会僵在那儿。
        std::unique_lock<std::mutex> lock(run->done_mutex);
        const auto done = [&run] { return run->download_done.load(); };
        if(!run->done_cv.wait_for(lock, std::chrono::milliseconds(300), done)) {
            const std::string url = run->url;
            lock.unlock();
            if(!url.empty()) http_abort_stream(url);
            lock.lock();
            run->done_cv.wait_for(lock, std::chrono::seconds(1), done);
        }
        lock.unlock();
        run->download.join();
    }

    // ALSA 是阻塞写,一次 write 最多等一个周期(10ms)就返回,所以这里不会久等。
    // 千万不能从外面 close 掉 fd —— 解码线程可能正卡在 write 里。
    if(run->thread.joinable()) run->thread.join();
}

bool playing() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_run != nullptr;
}

bool buffering() { return g_buffering.load(); }

uint64_t generation() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_next_gen;
}

bool poll(PlayerEvent &out) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if(g_events.empty()) return false;
    out = g_events.front();
    g_events.pop_front();
    return true;
}

bool set_volume(int percent) {
    if(percent < 0) percent = 0;
    if(percent > 100) percent = 100;
    g_volume = percent;
    // 小尾巴输出时声音的增益在硬件控件里(见 decode_loop),音量键得直接写过去,
    // 不然界面上的百分比在变、实际音量不动。
    if(g_usb_dac_out.load() && !g_dac_pcm.empty()) alsa_hw_volume_set(g_dac_pcm, percent);
    return true;
}

void set_eq_filter(const std::string &filter) {
    std::lock_guard<std::mutex> lock(g_filter_mutex);
    g_filter = filter;
    g_filter_gen++;
}

void set_cache_dir(const std::string &dir) {
    std::lock_guard<std::mutex> lock(g_cache_mutex);
    g_cache_dir = dir;
}

}  // namespace player
