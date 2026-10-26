#include "fm_video.h"

#include "process_utils.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

constexpr double kMaxFps = 30.0;  // A53 到这儿就顶了,再高只是白烧 CPU

bool read_full(int fd, void *buf, size_t n) {
    uint8_t *p = (uint8_t *)buf;
    while(n > 0) {
        ssize_t r = read(fd, p, n);
        if(r > 0) {
            p += r;
            n -= (size_t)r;
        } else if(r == 0) {
            return false;  // EOF
        } else if(errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
    return true;
}

// ffprobe 的 "30000/1001" 这种分数字符串。
double parse_rational(const std::string &s) {
    size_t slash = s.find('/');
    if(slash == std::string::npos) {
        double v = atof(s.c_str());
        return v > 0 ? v : 0;
    }
    double num = atof(s.substr(0, slash).c_str());
    double den = atof(s.substr(slash + 1).c_str());
    if(den <= 0) return 0;
    return num / den;
}

// 从 "key=value\n" 这种输出里取一个键。找不到返回空串。
std::string probe_value(const std::string &text, const char *key) {
    std::string needle = std::string(key) + "=";
    size_t pos = 0;
    while(pos < text.size()) {
        size_t end = text.find('\n', pos);
        if(end == std::string::npos) end = text.size();
        std::string line = text.substr(pos, end - pos);
        while(!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if(line.compare(0, needle.size(), needle) == 0) return line.substr(needle.size());
        pos = end + 1;
    }
    return {};
}

}  // namespace

VideoPlayer::~VideoPlayer() {
    close();
}

bool VideoPlayer::open(const std::string &path, int max_w, int max_h, std::string &err) {
    close();
    err.clear();

    if(max_w < 1) max_w = 1;
    if(max_h < 1) max_h = 1;

    // 先问元数据:尺寸决定缩放目标,帧率决定 -r(位置就是靠它的帧数算出来的),
    // 时长给进度条用。
    std::string probe = process::run_capture(
        {"ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries",
         "stream=width,height,r_frame_rate", "-show_entries", "format=duration",
         "-of", "default=nw=1", path},
        15000);

    int sw = atoi(probe_value(probe, "width").c_str());
    int sh = atoi(probe_value(probe, "height").c_str());
    if(sw <= 0 || sh <= 0) {
        err = "读不出视频尺寸(不是视频,或 ffprobe 不认识这个封装)";
        return false;
    }

    double scale = 1.0;
    if(sw > max_w) scale = (double)max_w / sw;
    if(sh > max_h) {
        double s2 = (double)max_h / sh;
        if(s2 < scale) scale = s2;
    }
    w_ = std::max(2, (int)(sw * scale) & ~1);
    h_ = std::max(2, (int)(sh * scale) & ~1);

    fps_ = parse_rational(probe_value(probe, "r_frame_rate"));
    if(fps_ < 1.0) fps_ = 25.0;
    if(fps_ > kMaxFps) fps_ = kMaxFps;

    duration_ = atof(probe_value(probe, "duration").c_str());
    if(duration_ < 0) duration_ = 0;

    path_ = path;
    frame_.assign((size_t)w_ * h_, 0);

    if(!spawn(0.0)) {
        err = "启动 ffmpeg 失败";
        frame_.clear();
        path_.clear();
        return false;
    }

    quit_ = false;
    paused_ = false;
    thread_ = std::thread(&VideoPlayer::reader_loop, this);
    return true;
}

bool VideoPlayer::spawn(double start_sec) {
    stop_child();

    int pfd[2];
    if(pipe(pfd) != 0) return false;

    char start[32];
    snprintf(start, sizeof(start), "%.3f", start_sec);
    char filter[96];
    // fast_bilinear:软解那点预算全花在解码上比花在重采样上值。
    snprintf(filter, sizeof(filter), "scale=%d:%d:flags=fast_bilinear", w_, h_);
    char rate[16];
    snprintf(rate, sizeof(rate), "%.4f", fps_);

    pid_t pid = fork();
    if(pid < 0) {
        ::close(pfd[0]);
        ::close(pfd[1]);
        return false;
    }

    if(pid == 0) {
        // 子进程:stdout 接管道,stderr 丢掉(不然它往控制台写日志会跟帧数据抢终端)。
        dup2(pfd[1], STDOUT_FILENO);
        int devnull = ::open("/dev/null", O_WRONLY);
        if(devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            ::close(devnull);
        } else {
            ::close(STDERR_FILENO);
        }
        ::close(pfd[0]);
        ::close(pfd[1]);

        // -re 排在 -i 前面:按片子自己的帧率读输入,管道那头就是实时速度。
        // 没有它,ffmpeg 会全速解完,整段片子几秒钟就放完了。
        execlp("ffmpeg", "ffmpeg", "-v", "error", "-re", "-ss", start, "-i",
               path_.c_str(), "-an", "-vf", filter, "-r", rate, "-pix_fmt", "rgb565le",
               "-f", "rawvideo", "-", (char *)nullptr);
        _exit(127);
    }

    ::close(pfd[1]);
    fd_ = pfd[0];
    pid_ = pid;

    {
        std::lock_guard<std::mutex> lk(mu_);
        ready_ = false;
        eof_ = false;
        frames_ = 0;
    }
    base_sec_ = start_sec;
    return true;
}

void VideoPlayer::stop_child() {
    if(fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    if(pid_ > 0) {
        kill(pid_, SIGKILL);
        // 不 wait 就会留一个僵尸;管道那头已经被 SIGKILL 打断,不会卡住。
        while(waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {
        }
        pid_ = -1;
    }
}

void VideoPlayer::reader_loop() {
    const size_t frame_bytes = (size_t)w_ * h_ * 2;
    for(;;) {
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_space_.wait(lk, [this] { return quit_.load() || (!paused_.load() && !ready_); });
            if(quit_.load()) break;
        }

        // 这一步在锁外:ready_ 还是 false,界面不会来读这块缓冲。
        bool got = read_full(fd_, frame_.data(), frame_bytes);

        std::lock_guard<std::mutex> lk(mu_);
        if(quit_.load()) break;
        if(!got) {
            eof_ = true;
            break;
        }
        ready_ = true;
        ++frames_;
    }
}

void VideoPlayer::close() {
    quit_ = true;
    cv_space_.notify_all();
    if(thread_.joinable()) thread_.join();
    stop_child();
    {
        std::lock_guard<std::mutex> lk(mu_);
        ready_ = false;
        eof_ = false;
        frames_ = 0;
    }
    frame_.clear();
    path_.clear();
    w_ = h_ = 0;
    duration_ = 0;
    base_sec_ = 0;
    quit_ = false;
    paused_ = false;
}

void VideoPlayer::set_paused(bool on) {
    paused_ = on;
    cv_space_.notify_all();
}

bool VideoPlayer::at_end() const {
    std::lock_guard<std::mutex> lk(mu_);
    return eof_ && !ready_;
}

double VideoPlayer::position() const {
    std::lock_guard<std::mutex> lk(mu_);
    double pos = base_sec_ + (double)frames_ / fps_;
    if(duration_ > 0 && pos > duration_) pos = duration_;
    return pos;
}

bool VideoPlayer::seek(double sec) {
    if(path_.empty() || !is_open()) return false;
    if(sec < 0) sec = 0;
    if(duration_ > 0 && sec > duration_) sec = duration_;

    // quit_ 得先落下去:读线程此刻可能正卡在 read() 上等这一帧的剩余字节,管道
    // 一关它就会拿个短读返回,然后看到 quit_ 自己退出去。
    quit_ = true;
    cv_space_.notify_all();
    if(thread_.joinable()) thread_.join();
    quit_ = false;

    if(!spawn(sec)) return false;
    thread_ = std::thread(&VideoPlayer::reader_loop, this);
    return true;
}

bool VideoPlayer::take_frame(uint16_t *dst) {
    if(!dst || w_ <= 0 || h_ <= 0) return false;
    std::lock_guard<std::mutex> lk(mu_);
    if(!ready_) return false;
    memcpy(dst, frame_.data(), (size_t)w_ * h_ * 2);
    ready_ = false;
    cv_space_.notify_one();
    return true;
}
