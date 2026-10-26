#include "typing_click.h"

#include "click_samples.h"
#include "linux_audio.h"
#include "settings.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

// 采样率跟着 UAC 声卡走(它只认 48k/S16_LE/立体声)。
static constexpr int TC_SAMPLE_RATE = 48000;
static constexpr int TC_STEREO = 2;
static constexpr long long TC_IDLE_MS = 30LL * 1000;  // 闲置 30s 拆音频
static constexpr int TC_MAX_N = 8;                    // 待播声数上限
static constexpr int TC_GAP_MS = 30;                  // 多声之间的基准静音间隔

// ── 一次敲击 ────────────────────────────────────────────────────────────────
// mono 是这次的波形(单声道),gain/pan 是这次额外的音量与声像微变。
struct Hit {
    std::vector<int16_t> mono;
    double gain = 1.0;
    double pan = 0.0;
};

static double unif(std::mt19937 &rng, double lo, double hi) {
    return std::uniform_real_distribution<double>(lo, hi)(rng);
}

static int clamp16(long v) { return v > 32767 ? 32767 : v < -32767 ? -32767 : (int)v; }

// 采样音色:随机挑一个 take,按随机步长重采样(步长>1 读得快=音变高)。
// 线性插值够用——这些 take 都只有几十毫秒,而且后面还有随机变调盖着。
static std::vector<int16_t> resample_take(const ClickTake &tk, double step) {
    const int n = (int)(tk.frames / step);
    std::vector<int16_t> mono((size_t)(n > 0 ? n : 1));
    for(int i = 0; i < n; i++) {
        const double pos = i * step;
        const int i0 = (int)pos;
        const int i1 = i0 + 1 < tk.frames ? i0 + 1 : tk.frames - 1;
        const double f = pos - i0;
        mono[(size_t)i] = (int16_t)lround(tk.pcm[i0] * (1.0 - f) + tk.pcm[i1] * f);
    }
    return mono;
}

static void make_hit(const std::string &timbre, std::mt19937 &rng, Hit &h) {
    const ClickSet *set = click_sample_set(timbre.c_str());
    if(!set) {  // 名字没对上(配置坏了):这一声干脆不响,别留上一声的波形
        h.mono.clear();
        return;
    }
    const ClickTake &tk = set->takes[rng() % (unsigned)set->n];
    const double detune = unif(rng, -set->detune_pct, set->detune_pct) / 100.0;
    h.mono = resample_take(tk, 1.0 + detune);
    h.gain = set->gain_pct / 100.0 * unif(rng, 0.92, 1.08);
    h.pan = unif(rng, -0.12, 0.12);
}

// ── 播放线程 ────────────────────────────────────────────────────────────────
// 故意泄漏:退出时不能让它们跑静态析构。点击线程是 detached 的,退出时它基本都还挂在
// 下面的 wait_for 里,而 glibc 的 pthread_cond_destroy(~condition_variable)要等到最后一个
// waiter 离开才返回 —— 那一下就是「回启动器」卡住的二十几秒(要等满整个 TC_IDLE_MS)。
// 用 new 出来的对象就没有静态析构可跑,进程照旧立刻退出,漏这一点无所谓(马上就没了)。
static std::mutex &g_mu = *new std::mutex;
static std::condition_variable &g_cv = *new std::condition_variable;
static std::deque<int> g_pending;  // 每个元素 = 一次 play 请求要连响几声
static bool g_thread_started = false;
static bool g_release = false;

// 音量靠软件增益做:裸 ioctl 够不着 mixer(ESP32 那份是写 codec 寄存器),
// 效果等价,而且改音量不用重开设备。
static void play_batch(AlsaPcm &pcm, std::mt19937 &rng, std::vector<int16_t> &out, int count) {
    const std::string timbre =
        click_timbre_current_name(g_settings.get("click_timbre", "mx_brown_pbt").c_str());
    const int vol = atoi(g_settings.get("click_volume", "80").c_str());
    if(vol <= 0) return;  // 静音档:这次请求照旧消耗掉,只是不写音频
    const double vol_gain = (vol > 100 ? 100 : vol) / 100.0;

    out.clear();
    Hit h;
    for(int k = 0; k < count; k++) {
        // count > 1(上屏按字数触发)时逐声重合成,所以连着几下也是不同的声音。
        make_hit(timbre, rng, h);
        if(h.mono.empty()) continue;
        const double g = vol_gain * h.gain;
        const double gl = g * (1.0 - h.pan * 0.5), gr = g * (1.0 + h.pan * 0.5);
        out.reserve(out.size() + h.mono.size() * TC_STEREO + 1024);
        for(int16_t v : h.mono) {
            out.push_back((int16_t)clamp16(lround(v * gl)));
            out.push_back((int16_t)clamp16(lround(v * gr)));
        }
        // 声与声之间的间隔也抖一点,固定的 30ms 听起来像节拍器
        const int gap = (int)(TC_GAP_MS * unif(rng, 0.8, 1.25)) * TC_SAMPLE_RATE / 1000;
        out.insert(out.end(), (size_t)gap * TC_STEREO, 0);
    }
    if(out.empty()) return;
    if(!pcm.is_open()) {
        // 40ms 的 buffer:打字音要的是「敲一下立刻响」,不能让驱动给几百毫秒
        if(!pcm.open(alsa_uac_pcm(0, true).c_str(), true, TC_SAMPLE_RATE, TC_STEREO, 40)) return;
    }
    pcm.write(out.data(), out.size() * sizeof(int16_t));
}

// 常驻线程:没活干就等着,闲置超过 TC_IDLE_MS 就把设备关掉(别一直占着那个 PCM 节点)。
static void click_thread() {
    AlsaPcm pcm;
    std::vector<int16_t> out;
    // 种子只用时钟:内核老、熵池说不准,不值得为它去开 /dev/urandom。这里要的是
    // 「每次不一样」,不是密码学随机。
    std::mt19937 rng((unsigned)std::chrono::steady_clock::now().time_since_epoch().count());

    while(true) {
        int count = 0;
        {
            std::unique_lock<std::mutex> lk(g_mu);
            g_cv.wait_for(lk, std::chrono::milliseconds(TC_IDLE_MS),
                          [] { return !g_pending.empty() || g_release; });
            if(g_release) g_pending.clear();
            if(g_pending.empty()) {
                const bool closing = g_release || pcm.is_open();
                g_release = false;
                lk.unlock();
                // 关设备要拿 ioctl,别握着锁做——UI 线程那边还等着进来入队
                if(closing) pcm.close();
                continue;
            }
            count = g_pending.front();
            g_pending.pop_front();
            lk.unlock();
        }
        play_batch(pcm, rng, out, count);
    }
}

void typing_click_play(int count) {
    if(count < 1) count = 1;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        size_t pending = 0;
        for(int c : g_pending) pending += (size_t)c;
        if(pending >= (size_t)TC_MAX_N) return;  // 已经排满:丢掉这次,别让声音越拖越远
        if(pending + (size_t)count > (size_t)TC_MAX_N) count = TC_MAX_N - (int)pending;
        g_pending.push_back(count);
        if(!g_thread_started) {
            g_thread_started = true;
            std::thread(click_thread).detach();
        }
    }
    g_cv.notify_one();
}

void typing_click_release() {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_pending.clear();
        if(!g_thread_started) return;  // 线程还没起就别立释放旗,否则第一次播会被它吞掉
        g_release = true;
    }
    g_cv.notify_one();
}
