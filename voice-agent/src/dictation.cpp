// 听写服务(见 include/dictation.h 里那段说明)。百度短语音识别的那几个函数是从
// pjournal-lvgl-typix/src/voice_input.cpp 原样搬过来的 —— 算法一个字没动,只换了两处
// 依赖:Key 从 config/ 读(不再碰 app 的 settings),临时 PCM 用 mkstemp(不再拼 /tmp 名字)。

#include "dictation.h"

#include "audio_pipe.h"
#include "log.h"
#include "process_utils.h"
#include "store.h"
#include "typix_voice.h"

#include "json_parser.h"

#include <atomic>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <set>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

using typix_frame::Frame;
using typix_frame::bool_text;
using typix_frame::make_frame;
using typix_voice_ipc::kOpBye;
using typix_voice_ipc::kOpError;
using typix_voice_ipc::kOpStart;
using typix_voice_ipc::kOpStatus;
using typix_voice_ipc::kOpStop;
using typix_voice_ipc::kOpText;
using typix_voice_ipc::VoiceChannel;

namespace va {

namespace {

// 百度短语音识别单次上限 60s,留点余量。
constexpr int kMaxSeconds = 55;
// 松手太快:这点音频送上去也只会换回一个「没听清」,不如本地就断了。
constexpr size_t kMinSamples = (size_t)kVoiceRate / 3;

std::atomic<bool> g_stop{false};
int g_listen_fd = -1;
std::thread g_accept_thread;
std::mutex g_conn_mu;
std::set<int> g_conn_fds;  // 只为了停服务时能打断在跑的会话

Frame status_frame(bool active, bool recording, const std::string &text) {
    return make_frame(kOpStatus, {bool_text(active), bool_text(recording), text});
}

// ── 百度短语音识别 ──────────────────────────────────────────────────────────
std::string url_encode(const std::string &s) {
    static const char *hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size());
    for(unsigned char c : s) {
        if(isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out += (char)c;
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 0x0F];
        }
    }
    return out;
}

// 一个几十字节的文本文件读到串尾,顺手把行尾去掉(sysfs 那些属性文件都带个 \n)。
std::string read_text_file(const std::string &path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if(fd < 0) return std::string();
    std::string out;
    char buf[256];
    ssize_t n;
    while((n = ::read(fd, buf, sizeof buf)) > 0) out.append(buf, (size_t)n);
    ::close(fd);
    while(!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return out;
}

// cuid 只是百度用来区分设备的,取第一个非 lo 网卡的 MAC 拼一个(ESP32 那份用 WiFi MAC)。
std::string baidu_cuid() {
    std::string mac;
    DIR *d = ::opendir("/sys/class/net");
    if(d) {
        while(struct dirent *e = ::readdir(d)) {
            const std::string name = e->d_name;
            if(name == "." || name == ".." || name == "lo") continue;
            std::string v = read_text_file("/sys/class/net/" + name + "/address");
            if(!v.empty()) {
                mac = v;
                break;
            }
        }
        ::closedir(d);
    }
    std::string out = "typix-voice-";
    for(char c : mac)
        if(c != ':') out += c;
    return out;
}

std::mutex g_token_mu;
std::string g_token;
long long g_token_expire = 0;  // unix 秒

// token 是 30 天有效期,在 daemon 里缓一份比每个 app 各缓一份更合适:全机器只有它会
// 去换 token。
bool baidu_get_token(const std::string &api_key, const std::string &secret_key,
                     std::string &token, std::string &err) {
    const long long now = (long long)time(nullptr);
    {
        std::lock_guard<std::mutex> lk(g_token_mu);
        if(!g_token.empty() && now < g_token_expire) {
            token = g_token;
            return true;
        }
    }
    const std::string url =
        "https://aip.baidubce.com/oauth/2.0/token?grant_type=client_credentials&client_id=" +
        url_encode(api_key) + "&client_secret=" + url_encode(secret_key);
    const std::string body = process::run_capture({"curl", "-sS", "-m", "20", url}, 25000);
    const JsonValue root = JsonValue::parse(body);
    if(!root.isObject() || !root.has("access_token")) {
        const std::string desc =
            root.isObject() && root.has("error_description") ? root["error_description"].asString() : "";
        err = desc.empty() ? "Token响应无效" : desc;
        return false;
    }
    token = root["access_token"].asString();
    if(token.empty()) {
        err = "Token响应无效";
        return false;
    }
    // expires_in 一般是 30 天,提前 5 分钟作废,省得卡在边界上白跑一次
    long long ttl = (long long)root["expires_in"].asInt(0);
    if(ttl <= 300) ttl = 86400;
    std::lock_guard<std::mutex> lk(g_token_mu);
    g_token = token;
    g_token_expire = now + ttl - 300;
    return true;
}

bool baidu_asr(const std::vector<int16_t> &pcm, std::string &text, std::string &err) {
    const std::string api_key = config_get("baidu_asr_api_key");
    const std::string secret_key = config_get("baidu_asr_secret_key");
    if(api_key.empty() || secret_key.empty()) {
        // 状态栏右边还有时钟/信号/电量,文案太长会压上去,这里挑最短的说法
        err = "请先设置百度Key";
        return false;
    }
    if(!process::command_exists("curl")) {
        err = "未找到 curl";
        return false;
    }
    std::string token;
    if(!baidu_get_token(api_key, secret_key, token, err)) return false;
    if(pcm.empty()) {
        err = "没有录到语音";
        return false;
    }

    // 必须走临时文件:run_capture 的子进程 stdin 接的是 /dev/null,--data-binary @- 收不到东西。
    // mkstemp 而不是拼 /tmp 里的名字:目录对谁都可写,猜得中的文件名谁都能先占上。
    char tmpl[] = "/tmp/typix-voice-XXXXXX";
    const int tfd = ::mkstemp(tmpl);
    if(tfd < 0) {
        err = "无法写入录音文件";
        return false;
    }
    {
        const char *p = (const char *)pcm.data();
        size_t left = pcm.size() * sizeof(int16_t);
        while(left > 0) {
            const ssize_t n = ::write(tfd, p, left);
            if(n <= 0) break;
            p += n;
            left -= (size_t)n;
        }
        ::close(tfd);
        if(left > 0) {
            ::unlink(tmpl);
            err = "无法写入录音文件";
            return false;
        }
    }
    const std::string path = tmpl;
    const std::string url = "https://vop.baidu.com/server_api?dev_pid=1537&cuid=" +
                            url_encode(baidu_cuid()) + "&token=" + url_encode(token);
    const std::string body = process::run_capture({"curl", "-sS", "-m", "45", "-H",
                                                   "Content-Type: audio/pcm;rate=16000",
                                                   "--data-binary", "@" + path, url},
                                                  60000);
    ::unlink(path.c_str());

    const JsonValue root = JsonValue::parse(body);
    if(!root.isObject()) {
        err = "百度响应解析失败";
        return false;
    }
    const int err_no = root.has("err_no") ? root["err_no"].asInt(-1) : -1;
    if(err_no != 0) {
        const std::string msg = root.has("err_msg") ? root["err_msg"].asString() : "";
        err = msg.empty() ? ("百度返回错误 " + std::to_string(err_no)) : msg;
        return false;
    }
    if(root.has("result") && root["result"].isArray() && root["result"].size() > 0)
        text = root["result"][0].asString();
    if(text.empty()) {
        err = "百度未识别到文字";
        return false;
    }
    return true;
}

// 送上去之前先量一眼:够不够响、有没有削顶。RMS 太低(几十)是电平不够,ASR 只能靠猜;
// 削顶不为 0 是增益拧过头,波形削平了谐波全错 —— 两种都实打实地掉识别率。量的是
// **送百度的那份 PCM**(已过降混、抗混叠和 ×kMicGain),所以口径就是 ASR 看到的口径。
void log_pcm_stats(const std::vector<int16_t> &pcm) {
    if(pcm.empty()) return;
    double sum2 = 0;
    int peak = 0;
    size_t clipped = 0;
    for(const int16_t s : pcm) {
        const int v = s;
        sum2 += (double)v * (double)v;
        const int a = v < 0 ? -v : v;
        if(a > peak) peak = a;
        // 距满刻度 0.2dB 以内就当作已经削平了(留一点余量,免得把正常的大声误判成削顶)
        if(a >= 32000) clipped++;
    }
    const double n = (double)pcm.size();
    const double rms = std::sqrt(sum2 / n);
    const double dbfs = rms > 0 ? 20.0 * std::log10(rms / 32768.0) : -200.0;
    va::log_msg("听写:PCM %.2f秒 rms=%.0f(%.1fdBFS) 峰值=%d(%.0f%%) 削顶=%.2f%%",
                n / (double)kVoiceRate, rms, dbfs, peak, 100.0 * (double)peak / 32768.0,
                100.0 * (double)clipped / n);
}

// 双声道分头统计:分辨「信号为什么这么轻」的两种原因 —— 增益不够,还是两颗麦反相相加
// 互相抵消(corr→-1 时 (L+R)/2 会吃掉一大截,该取一路而不是相加)。
// 必须先扣均值:ES8389 的 ADC 有直流偏置,不扣的话方差被直流占满,corr 会假性接近 +1。
struct ChannelStats {
    double s_l = 0, s_r = 0, s_ll = 0, s_rr = 0, s_lr = 0;
    long long n = 0;

    void add(const int16_t *interleaved, size_t nframes) {
        for(size_t i = 0; i < nframes; i++) {
            const double l = interleaved[i * 2], r = interleaved[i * 2 + 1];
            s_l += l;
            s_r += r;
            s_ll += l * l;
            s_rr += r * r;
            s_lr += l * r;
        }
        n += (long long)nframes;
    }
};

void log_channel_stats(const ChannelStats &c) {
    if(c.n <= 0) return;
    const double n = (double)c.n;
    const double mean_l = c.s_l / n, mean_r = c.s_r / n;
    double var_l = c.s_ll / n - mean_l * mean_l;
    double var_r = c.s_rr / n - mean_r * mean_r;
    if(var_l < 0) var_l = 0;
    if(var_r < 0) var_r = 0;
    const double cov = c.s_lr / n - mean_l * mean_r;
    const double denom = std::sqrt(var_l * var_r);
    const double corr = denom > 1e-9 ? cov / denom : 0.0;
    va::log_msg("听写:双声道 帧=%lld L rms=%.0f 直流=%+.0f | R rms=%.0f 直流=%+.0f | 相关=%+.3f",
                c.n, std::sqrt(var_l), mean_l, std::sqrt(var_r), mean_r, corr);
}

// ── 会话 ────────────────────────────────────────────────────────────────────

// 把结果推回去。返回 false 表示对端没了,调用方该收摊。
bool recognize_and_reply(VoiceChannel &chan, const std::vector<int16_t> &pcm) {
    std::string text, err;
    if(baidu_asr(pcm, text, err)) {
        va::log_msg("听写:识别出「%s」", text.c_str());
        if(!chan.send(make_frame(kOpText, {text}))) return false;
    } else {
        va::log_msg("听写:识别失败:%s", err.c_str());
        if(!chan.send(make_frame(kOpError, {err}))) return false;
    }
    return chan.send(status_frame(false, false, ""));
}

void serve_connection(int fd) {
    VoiceChannel chan(fd);
    std::mutex &mic_mu = va::mic_mutex();
    bool have_mic = false;
    bool recording = false;
    va::Mic mic;
    va::Downmixer dm;
    ChannelStats ch;
    std::vector<int16_t> pcm;
    std::vector<int16_t> stereo(1024 * 2);  // 1024 帧 ≈ 21ms:松手最多晚这么久才停
    std::vector<int16_t> mono;

    auto release_mic = [&]() {
        mic.close();
        if(have_mic) {
            mic_mu.unlock();
            have_mic = false;
        }
    };

    for(;;) {
        if(g_stop.load()) break;
        Frame f;
        // 没在录就长等,免得空转;录着的时候只瞄一眼(0 超时),好让松手在 ~21ms 内被看见。
        if(chan.recv(f, recording ? 0 : 200)) {
            if(f.op == kOpBye) {
                va::log_msg("听写:客户端主动断开 fd %d", fd);
                break;
            }
            if(f.op == kOpStart) {
                if(recording) continue;  // 重复的 START,忽略
                if(!mic_mu.try_lock()) {
                    va::log_msg("听写:麦克风被占着,拒了这次 START");
                    if(!chan.send(make_frame(kOpError, {"麦克风忙"}))) break;
                    if(!chan.send(status_frame(false, false, ""))) break;
                    continue;
                }
                have_mic = true;
                if(!mic.open()) {
                    release_mic();
                    if(!chan.send(make_frame(kOpError, {"麦克风打开失败"}))) break;
                    if(!chan.send(status_frame(false, false, ""))) break;
                    continue;
                }
                pcm.clear();
                pcm.reserve((size_t)kVoiceRate * kMaxSeconds);
                dm = va::Downmixer{};
                ch = ChannelStats{};
                recording = true;
                va::log_msg("听写:开始录音 fd %d", fd);
                if(!chan.send(status_frame(true, true, "● 录音中"))) break;
                continue;
            }
            if(f.op == kOpStop) {
                if(!recording) continue;  // 没在录就收到松手,忽略
                const bool too_short = pcm.size() < kMinSamples;
                recording = false;
                release_mic();
                va::log_msg("听写:松手,收到 %zu 个 16k 样本", pcm.size());
                log_pcm_stats(pcm);
                log_channel_stats(ch);
                if(!chan.send(status_frame(true, false, "识别中…"))) break;
                if(too_short) {
                    if(!chan.send(make_frame(kOpError, {"没有录到语音"}))) break;
                    if(!chan.send(status_frame(false, false, ""))) break;
                    continue;
                }
                if(!recognize_and_reply(chan, pcm)) break;
                pcm.clear();
                continue;
            }
            // 认不出的 op(包括 app 方向的 START/STOP/BYE 被发错了方向):丢掉继续等,
            // 别因为一帧看不懂就把整条连接判死。
        }
        if(!chan.connected()) break;

        if(recording) {
            const long n = mic.read_frames(stereo.data(), 1024);
            if(n < 0) {
                va::log_msg("听写:麦克风读失败 %ld", n);
                recording = false;
                release_mic();
                if(!chan.send(make_frame(kOpError, {"麦克风读失败"}))) break;
                if(!chan.send(status_frame(false, false, ""))) break;
                continue;
            }
            if(n > 0) {
                ch.add(stereo.data(), (size_t)n);
                mono.clear();
                dm.append(stereo.data(), (size_t)n, mono);
                if(!mono.empty()) pcm.insert(pcm.end(), mono.begin(), mono.end());
                if(pcm.size() >= (size_t)kVoiceRate * kMaxSeconds) {
                    // 撞到单次上限:自己停下来送去识别,不必干等用户松手。
                    recording = false;
                    release_mic();
                    va::log_msg("听写:录到 %d 秒上限,自动收尾", kMaxSeconds);
                    log_pcm_stats(pcm);
                    log_channel_stats(ch);
                    if(!chan.send(status_frame(true, false, "识别中…"))) break;
                    if(!recognize_and_reply(chan, pcm)) break;
                    pcm.clear();
                }
            }
        }
    }

    if(recording) mic.close();
    if(have_mic) mic_mu.unlock();
    {
        // 先摘号再关 fd:fd 号关了会被复用,留着号会让停服务那条路 shutdown 到别人身上。
        std::lock_guard<std::mutex> lk(g_conn_mu);
        g_conn_fds.erase(fd);
    }
    chan.close();
    va::log_msg("听写:客户端 fd %d 断开", fd);
}

void accept_loop() {
    while(!g_stop.load()) {
        pollfd p{};
        p.fd = g_listen_fd;
        p.events = POLLIN;
        const int pr = ::poll(&p, 1, 200);
        if(pr <= 0) continue;
        const int cfd = ::accept(g_listen_fd, nullptr, nullptr);
        if(cfd < 0) {
            if(errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            if(g_stop.load()) break;
            va::log_msg("听写:accept: %s", strerror(errno));
            continue;
        }
        ::fcntl(cfd, F_SETFD, FD_CLOEXEC);

        // 目录 0755 + socket 0600 + 核 uid,和 typix-imed 一样的三道。
        struct ucred cred {};
        socklen_t clen = sizeof cred;
        if(::getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) != 0 || cred.uid != getuid()) {
            va::log_msg("听写:拒绝来自 uid %ld 的连接", (long)cred.uid);
            ::close(cfd);
            continue;
        }
        {
            std::lock_guard<std::mutex> lk(g_conn_mu);
            g_conn_fds.insert(cfd);
        }
        va::log_msg("听写:客户端 fd %d 接入", cfd);
        std::thread(serve_connection, cfd).detach();
    }
}

}  // namespace

bool dictation_start_server() {
    const std::string path = VoiceChannel::default_path();
    if(path.empty()) {
        va::log_msg("听写:拿不到 socket 路径(HOME 没设?)");
        return false;
    }
    const size_t slash = path.find_last_of('/');
    const std::string dir = slash == std::string::npos ? std::string() : path.substr(0, slash);
    if(!dir.empty() && ::mkdir(dir.c_str(), 0755) != 0 && errno != EEXIST) {
        va::log_msg("听写:mkdir %s: %s", dir.c_str(), strerror(errno));
        return false;
    }

    // 已经有一个在跑的话让给它(runsv 可能会在我们还没退干净时又拉一个起来),抢着
    // bind 只会把前一个的客户端弄丢。
    {
        VoiceChannel probe;
        if(probe.connect()) {
            va::log_msg("听写:%s 上已经有人在听着了", path.c_str());
            return false;
        }
    }
    // 上一份进程留下的 socket 文件(bind 会 EADDRINUSE)。上面探过了,真活着不会走到这。
    ::unlink(path.c_str());

    if(path.size() + 1 > sizeof(sockaddr_un::sun_path)) {
        va::log_msg("听写:socket 路径太长:%s", path.c_str());
        return false;
    }
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if(fd < 0) {
        va::log_msg("听写:socket: %s", strerror(errno));
        return false;
    }
    ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    ::fcntl(fd, F_SETFL, O_NONBLOCK);

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    if(::bind(fd, (sockaddr *)&addr, sizeof addr) != 0) {
        va::log_msg("听写:bind %s: %s", path.c_str(), strerror(errno));
        ::close(fd);
        return false;
    }
    ::chmod(path.c_str(), 0600);
    if(::listen(fd, 16) != 0) {
        va::log_msg("听写:listen: %s", strerror(errno));
        ::close(fd);
        return false;
    }
    g_listen_fd = fd;
    g_stop = false;
    g_accept_thread = std::thread(accept_loop);
    va::log_msg("听写服务在 %s 上等着", path.c_str());
    return true;
}

void dictation_stop_server() {
    g_stop = true;
    // accept_loop 的 poll 最多睡 200ms,不用去动那个 fd 就能等它自己退。
    if(g_accept_thread.joinable()) g_accept_thread.join();
    if(g_listen_fd >= 0) {
        ::close(g_listen_fd);
        g_listen_fd = -1;
    }
    std::lock_guard<std::mutex> lk(g_conn_mu);
    for(int cfd : g_conn_fds) ::shutdown(cfd, SHUT_RDWR);
}

}  // namespace va
