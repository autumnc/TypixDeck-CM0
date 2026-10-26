#include "video.h"

#include "api.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fcntl.h>
#include <signal.h>
#include <stdexcept>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

namespace bili {

namespace {

uint32_t now_ms() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint32_t(ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL);
}

// 最近邻缩放。360p 放大到 1024×576 这点差别不值得上双线性 —— 每帧几十万次乘法
// 在这颗 A53 上是实打实的开销,而画面本来就是压缩过的。
//
// 源和目标都是 RGB565(解码器就出这个格式),所以内层只剩取址、查表、存,没有颜色转换。
// x 映射表由调用方缓存:sx[x] 只跟 (sw, dw) 有关,每帧重建一张 1024 项的表是白扔钱。
void scale_into(const uint16_t *src, int sw, int sh, uint16_t *dst, int dw, int dh,
                const std::vector<int> &sx) {
    if(dw == sw && dh == sh) {
        std::copy_n(src, size_t(sw) * size_t(sh), dst);
        return;
    }
    for(int y = 0; y < dh; y++) {
        const uint16_t *row = src + size_t(int64_t(y) * sh / dh) * size_t(sw);
        uint16_t *out = dst + size_t(y) * size_t(dw);
        for(int x = 0; x < dw; x++) out[x] = row[sx[size_t(x)]];
    }
}

// 一次最多从 ffmpeg 管道里搬这么多。360p 一帧 345KB,64K 的读缓冲比原来的 8K 少一个
// 数量级的 read() 系统调用。
constexpr size_t kReadBudget = 768 * 1024;
constexpr size_t kReadChunk = 64 * 1024;

}  // namespace

VideoPlayer::~VideoPlayer() { stop(); }

void VideoPlayer::set_viewport(int w, int h) {
    w = std::clamp(w, 16, 1920);
    h = std::clamp(h, 16, 1088);
    if(w == view_w_ && h == view_h_) return;
    view_w_ = w;
    view_h_ = h;
    scaled_.assign(size_t(view_w_) * size_t(view_h_), 0);
    if(src_w_ > 0 && !last_src_.empty()) {
        rescale();
        serial_++;
    }
}

// 把 last_src_ 按当前视口重排进 scaled_。x 映射表跟着 (src_w_, view_w_) 缓存 ——
// 只在源尺寸或视口变了的时候重建。
void VideoPlayer::rescale() {
    if(src_w_ <= 0 || src_h_ <= 0 || view_w_ <= 0 || view_h_ <= 0 || last_src_.empty()) return;
    if(sx_src_w_ != src_w_ || sx_view_w_ != view_w_) {
        sx_.resize(size_t(view_w_));
        for(int x = 0; x < view_w_; x++) sx_[size_t(x)] = int(int64_t(x) * src_w_ / view_w_);
        sx_src_w_ = src_w_;
        sx_view_w_ = view_w_;
    }
    scale_into(last_src_.data(), src_w_, src_h_, scaled_.data(), view_w_, view_h_, sx_);
}

bool VideoPlayer::spawn(double start_seconds) {
    int vp[2] = {-1, -1}, cp[2] = {-1, -1};
    if(pipe2(vp, O_CLOEXEC) != 0 || pipe2(cp, O_CLOEXEC) != 0) {
        if(vp[0] >= 0) { close(vp[0]); close(vp[1]); }
        if(cp[0] >= 0) { close(cp[0]); close(cp[1]); }
        return false;
    }
    fcntl(vp[0], F_SETPIPE_SZ, 512 * 1024);   // 不成就用默认 64K,不致命

    std::vector<std::string> args = {
        "ffmpeg", "-hide_banner", "-loglevel", "error", "-nostdin",
        "-user_agent", "Mozilla/5.0",
        "-headers", "Referer: https://www.bilibili.com/\r\n",
        "-reconnect", "1", "-reconnect_streamed", "1", "-reconnect_delay_max", "5",
        // 没有音轨时 ALSA 那条背压就不存在了,视频管道会全速吐帧。这条把输入读速钉在
        // 1 倍速上,有音轨时它也不冲突(只是再上一层限速)。
        "-readrate", "1",
    };
    if(start_seconds > 0.5) {
        args.push_back("-ss");
        args.push_back(std::to_string(start_seconds));
    }
    args.push_back("-i");
    args.push_back(url_);
    for(const char *a : {"-map", "0:v:0", "-f", "yuv4mpegpipe", "-pix_fmt", "yuv420p", "pipe:3",
                         "-map", "0:a:0?", "-ac", "2", "-ar", "48000", "-f", "alsa", "default"})
        args.push_back(a);

    std::vector<char *> argv;
    argv.reserve(args.size() + 1);
    for(std::string &a : args) argv.push_back(a.data());
    argv.push_back(nullptr);

    // PR_SET_PDEATHSIG 只在父进程**已经**死掉时才补发信号;fork 和 prctl 之间那一小段
    // 是空的,所以这里先记下自己的 pid,子进程起来后比对 getppid() —— 不等就说明父进程
    // 早没了,直接退出。注意这个 pid 必须在 fork **之前**取:子进程里 getpid() 是它自己。
    const pid_t self = getpid();
    const pid_t pid = fork();
    if(pid < 0) {
        close(vp[0]); close(vp[1]); close(cp[0]); close(cp[1]);
        return false;
    }
    if(pid == 0) {
        setpgid(0, 0);
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        if(getppid() != self) _exit(1);
        const int devnull = open("/dev/null", O_RDONLY);
        if(devnull >= 0) dup2(devnull, STDIN_FILENO);
        if(vp[1] != 3) dup2(vp[1], 3);
        for(int fd : {1, 2}) if(cp[1] != fd) dup2(cp[1], fd);
        if(vp[0] != 3) close(vp[0]);
        if(vp[1] != 3) close(vp[1]);
        close(cp[0]);
        if(cp[1] != 1 && cp[1] != 2) close(cp[1]);
        execvp("ffmpeg", argv.data());
        _exit(127);
    }
    close(vp[1]);
    close(cp[1]);
    setpgid(pid, pid);
    pid_ = pid;
    pipe_ = vp[0];
    console_ = cp[0];
    fcntl(pipe_, F_SETFL, O_NONBLOCK);
    fcntl(console_, F_SETFL, O_NONBLOCK);

    pos_base_ = start_seconds > 0.5 ? start_seconds : 0;
    started_ = last_frame_ = last_stats_ = now_ms();
    position = pos_base_;
    return true;
}

void VideoPlayer::start(const Stream &s) {
    stop();
    error.clear();
    ended = loaded = paused = false;
    if(!media_url(s.url)) throw std::runtime_error("无效的视频源");
    url_ = s.url;
    duration = s.duration;
    reader_ = Y4mReader{};
    lines_.clear();
    ffmpeg_tail_.clear();
    last_src_.clear();
    src_w_ = src_h_ = 0;
    if(!spawn(0)) throw std::runtime_error("无法启动解码器");
}

void VideoPlayer::reap() {
    if(pid_ <= 0) return;
    int status = 0;
    if(waitpid(pid_, &status, WNOHANG) != pid_) return;
    const pid_t old = pid_;
    pid_ = -1;
    kill(-old, SIGKILL);
    if(!error.empty()) { ended = true; return; }
    if(!loaded) {
        error = "视频打开失败";
        error += ffmpeg_tail_.empty() ? ",请检查网络后重试" : ":" + ffmpeg_tail_;
        ended = true;
        return;
    }
    if(!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        // ffmpeg 正常播完后退出码是 0;被 SIGTERM 掐掉(我们在 stop())那条路不会走到这里。
        if(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL) return;
        ended = true;
        return;
    }
    ended = true;
}

void VideoPlayer::read_pipe() {
    if(pipe_ < 0) return;
    if(buf_.size() != kReadChunk) buf_.resize(kReadChunk);
    size_t budget = kReadBudget;
    while(budget > 0) {
        const ssize_t n = read(pipe_, buf_.data(), std::min(buf_.size(), budget));
        if(n <= 0) break;
        budget -= size_t(n);
        const bool ok = reader_.feed(buf_.data(), size_t(n),
                                     [&](const uint16_t *, int w, int h, int, int) {
                                         src_w_ = w;
                                         src_h_ = h;
                                         // 读者刚把整帧写进它自己的 rgb_,和 last_src_ 换个底
                                         // —— 省掉每帧 640×360×2 = 460KB 的拷贝。换完把读者
                                         // 那边的尺寸补回来(第一帧它拿到的是空的),下一帧
                                         // convert() 才写得进去。
                                         last_src_.swap(reader_.buffer());
                                         reader_.buffer().resize(size_t(w) * size_t(h));
                                         if(view_w_ <= 0 || view_h_ <= 0) set_viewport(w, h);
                                         else rescale();
                                         serial_++;
                                         loaded = true;
                                         last_frame_ = now_ms();
                                     });
        if(!ok) {
            error = "视频格式或尺寸超出播放范围";
            break;
        }
    }
}

void VideoPlayer::read_console() {
    if(console_ < 0) return;
    char buf[2048];
    size_t remaining = 16384;
    ssize_t n;
    while(remaining > 0 && (n = read(console_, buf, std::min(sizeof buf, remaining))) > 0) {
        remaining -= size_t(n);
        lines_.append(buf, size_t(n));
        if(lines_.size() > 16384) lines_.erase(0, lines_.size() - 16384);
    }
    size_t at;
    while((at = lines_.find_first_of("\r\n")) != std::string::npos) {
        auto line = lines_.substr(0, at);
        lines_.erase(0, at + 1);
        const size_t b = line.find_first_not_of(" \t");
        const size_t e = line.find_last_not_of(" \t");
        if(b != std::string::npos) {
            line = line.substr(b, e - b + 1);
            if(line.size() > 120) line = line.substr(0, 117) + "...";
            ffmpeg_tail_ = line;
        }
        if(error.empty()) {
            if(line.find("403 Forbidden") != std::string::npos)
                error = "视频服务器拒绝访问(403),请返回后重试";
            // CDN 节点偶发 5XX(实测换一个节点再试就好),所以措辞是「重试」不是「失败」。
            else if(line.find("Server returned 5") != std::string::npos)
                error = "视频服务器暂时不可用,请返回后重试";
            else if(line.find("Failed to resolve hostname") != std::string::npos ||
                    line.find("Name or service not known") != std::string::npos)
                error = "DNS 解析失败,请检查设备 Wi-Fi";
            else if(line.find("Connection refused") != std::string::npos ||
                    line.find("Connection timed out") != std::string::npos)
                error = "连接视频服务器失败,请检查网络";
            else if(line.find("Invalid data found") != std::string::npos)
                error = "视频数据无法解码";
        }
    }
}

void VideoPlayer::pause() {
    if(!active() || !loaded) return;
    if(!paused) {
        if(duration > 0) position = std::min(position, double(duration));
        pos_base_ = position;
        paused = true;
        kill(-pid_, SIGSTOP);
    } else {
        paused = false;
        started_ = now_ms();
        kill(-pid_, SIGCONT);
        last_frame_ = now_ms();
    }
}

void VideoPlayer::seek(double seconds) {
    if(!active() || !std::isfinite(seconds)) return;
    const double target = std::clamp(seconds, 0.0, double(std::max(0, duration - 1)));
    const bool was_paused = paused;
    // 重启前先解冻,否则 SIGSTOP 的进程收不到后续信号处理,新进程也是新组。
    if(was_paused) kill(-pid_, SIGCONT);
    const pid_t old = pid_;
    pid_ = -1;
    if(pipe_ >= 0) { close(pipe_); pipe_ = -1; }
    if(console_ >= 0) { close(console_); console_ = -1; }
    if(old > 0) {
        kill(-old, SIGTERM);
        bool done = false;
        for(int i = 0; i < 25; i++) {
            if(waitpid(old, nullptr, WNOHANG) == old) { done = true; break; }
            usleep(10000);
        }
        if(!done) { kill(-old, SIGKILL); while(waitpid(old, nullptr, 0) < 0 && errno == EINTR) {} }
    }
    error.clear();
    ended = false;
    paused = false;
    reader_ = Y4mReader{};
    lines_.clear();
    ffmpeg_tail_.clear();
    last_src_.clear();
    src_w_ = src_h_ = 0;
    if(!spawn(target)) {
        error = "无法跳转播放位置";
        ended = true;
        return;
    }
    if(was_paused) {
        // 跳完还停在暂停状态:让新进程先跑起来拿到第一帧,再按住。
        usleep(120000);
        read_pipe();
        pos_base_ = position;
        paused = true;
        kill(-pid_, SIGSTOP);
    }
}

void VideoPlayer::poll() {
    if(!active()) return;
    read_pipe();
    read_console();
    const uint32_t now = now_ms();
    if(!paused && loaded)
        position = std::clamp(pos_base_ + double(now - started_) / 1000.0, 0.0,
                              duration > 0 ? double(duration) : 1e9);
    else if(paused)
        position = pos_base_;

    if(now - last_stats_ > 5000) {
        std::fprintf(stderr, "[bilibili] frames=%llu elapsed_ms=%u position_ms=%d paused=%d\n",
                     (unsigned long long)frames(), unsigned(now - started_), int(position * 1000),
                     int(paused));
        last_stats_ = now;
    }

    reap();
    if(ended) { stop(); return; }

    if(error.empty()) {
        if(!loaded && now - started_ > 30000) error = "视频加载超时,请检查网络后重试";
        else if(loaded && !paused && now - last_frame_ > 15000) error = "播放卡住了,请重试或跳过";
    }
    if(!error.empty()) { stop(); ended = true; }
}

void VideoPlayer::stop() {
    if(pid_ > 0) {
        std::fprintf(stderr, "[bilibili] stop frames=%llu position_ms=%d\n",
                     (unsigned long long)frames(), int(position * 1000));
        const pid_t old = pid_;
        pid_ = -1;
        kill(-old, SIGCONT);   // 可能还停在 SIGSTOP 上,TERM 对已停进程要等 CONT 才生效
        kill(-old, SIGTERM);
        bool done = false;
        for(int i = 0; i < 25; i++) {
            if(waitpid(old, nullptr, WNOHANG) == old) { done = true; break; }
            usleep(10000);
        }
        if(!done) {
            kill(-old, SIGKILL);
            while(waitpid(old, nullptr, 0) < 0 && errno == EINTR) {}
        }
    }
    if(pipe_ >= 0) { close(pipe_); pipe_ = -1; }
    if(console_ >= 0) { close(console_); console_ = -1; }
    buf_.clear();
    paused = false;
}

}  // namespace bili
