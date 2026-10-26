#include "player.h"

#include "y4m.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

using namespace std::chrono_literals;

// 输出固定 48k / S16_LE / 立体声:TypixDeck 那块 UAC 声卡只吃 48k(与 netease 同路)。
constexpr int kRate = 48000;
constexpr int kChannels = 2;
// ALSA 缓冲。太小会在主循环合成卡顿的时候 xrun,太大则暂停和停止要多等一会儿才
// 安静下来。200ms 是 netease 在同一个声卡上验证过的值。
constexpr int kBufferMs = 200;
// 音频线程一次读 20ms 的 PCM。
constexpr size_t kAudioFrames = 960;
// 视频管道放大到 1MB:一帧 YUV420 在 1024x576 上是 884KB,默认 64KB 的管道只装得下
// 1.5ms,一满 ffmpeg 就写不动音频了。
constexpr size_t kVideoPipeBytes = 1 << 20;
constexpr size_t kVideoChunk = 256 * 1024;

std::string tool_path(const char *env, const char *name) {
    const char *custom = getenv(env);
    if(custom && *custom) return custom;
    for(const char *dir : {"/usr/bin/", "/usr/local/bin/", "/bin/"}) {
        const std::string candidate = std::string(dir) + name;
        if(access(candidate.c_str(), X_OK) == 0) return candidate;
    }
    return name;  // 交给 execvp 的 PATH 兜底
}

std::string trim(std::string s) {
    const auto first = s.find_first_not_of(" \t\r\n");
    if(first == std::string::npos) return std::string();
    const auto last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

struct Capture {
    std::string out;
    int status = -1;
};

// 跑一个短命令收它的 stdout(问 ffprobe、探测解码器都走它)。最多留 32KB。
Capture run_capture(const std::vector<std::string> &args, int timeout_ms) {
    Capture result;
    int fds[2];
    if(pipe2(fds, O_CLOEXEC) != 0) return result;
    const pid_t pid = fork();
    if(pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return result;
    }
    if(pid == 0) {
        const int devnull = open("/dev/null", O_RDWR);
        dup2(devnull, 0);
        dup2(fds[1], 1);
        dup2(devnull, 2);
        if(devnull > 2) close(devnull);
        // 父进程的 evdev / fb / 声卡 fd 一个都别带过去。
        long maxfd = sysconf(_SC_OPEN_MAX);
        if(maxfd < 0 || maxfd > 4096) maxfd = 4096;
        for(int fd = 3; fd < (int)maxfd; ++fd) close(fd);
        std::vector<char *> av;
        for(const auto &s : args) av.push_back(const_cast<char *>(s.c_str()));
        av.push_back(nullptr);
        execvp(av[0], av.data());
        _exit(127);
    }
    close(fds[1]);
    fcntl(fds[0], F_SETFL, O_NONBLOCK);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    char buffer[4096];
    bool running = true;
    while(running && std::chrono::steady_clock::now() < deadline) {
        const ssize_t n = read(fds[0], buffer, sizeof buffer);
        if(n > 0) {
            if(result.out.size() < 32768) result.out.append(buffer, size_t(n));
            continue;
        }
        if(n == 0) break;
        if(errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) break;
        if(waitpid(pid, nullptr, WNOHANG) == pid) {
            running = false;
            break;
        }
        usleep(2000);
    }
    while(running && read(fds[0], buffer, sizeof buffer) > 0) {
        if(result.out.size() < 32768) result.out.append(buffer, size_t(sizeof buffer));
    }
    close(fds[0]);
    if(running) kill(pid, SIGKILL);
    int status = 0;
    waitpid(pid, &status, 0);
    result.status = status;
    return result;
}

// 设备上 6.1.6 带 h264_v4l2m2m;宿主上多半没有。探测一次并缓存 —— 比「先试硬解、
// 失败了再重启一遍」省一次起播的顿挫。
bool hardware_decoder() {
    static int cached = -1;
    if(cached >= 0) return cached != 0;
    const Capture capture =
        run_capture({tool_path("STREAMPLAYER_FFMPEG", "ffmpeg"), "-hide_banner", "-decoders"}, 4000);
    cached = capture.out.find("h264_v4l2m2m") != std::string::npos ? 1 : 0;
    return cached != 0;
}

bool progress_key(const std::string &line) {
    const auto equals = line.find('=');
    if(equals == std::string::npos) return false;
    const std::string key = line.substr(0, equals);
    // out_time_ 是 ffmpeg 6 的键(out_time_us/out_time_ms);ffmpeg 7 起又加了个给人看的
    // out_time=HH:MM:SS.ffffff,它不以 out_time_ 开头,漏了就会被当成报错日志收进 log_tail_。
    for(const char *known : {"frame", "fps", "stream_", "bitrate", "total_size", "out_time",
                             "dup_frames", "drop_frames", "speed", "progress"})
        if(key.rfind(known, 0) == 0) return true;
    return false;
}

}  // namespace

std::vector<std::string> player_command(const PlaybackSource &source, bool hardware_decode,
                                        bool audio) {
    std::vector<std::string> args;
    args.push_back(tool_path("STREAMPLAYER_FFMPEG", "ffmpeg"));
    args.push_back("-hide_banner");
    args.push_back("-loglevel");
    args.push_back("error");
    args.push_back("-nostdin");
    // -c:v 放在 -i 前面才是「选解码器」;放后面会被当成输出的编码器。
    if(hardware_decode) {
        args.push_back("-c:v");
        args.push_back("h264_v4l2m2m");
    }
    if(source.local && source.start > 0) {
        char seconds[32];
        snprintf(seconds, sizeof seconds, "%.3f", double(source.start) / 10000000.0);
        args.push_back("-ss");
        args.push_back(seconds);
    }
    args.push_back("-i");
    args.push_back(source.url);
    // 每个输出前面只 map 自己那一路 —— yuv4mpegpipe 不吃音轨。
    args.push_back("-map");
    args.push_back("0:v:0");
    args.push_back("-f");
    args.push_back("yuv4mpegpipe");
    args.push_back("pipe:1");
    if(audio) {
        args.push_back("-map");
        args.push_back("0:a:0");
        args.push_back("-f");
        args.push_back("s16le");
        args.push_back("-ar");
        args.push_back(std::to_string(kRate));
        args.push_back("-ac");
        args.push_back(std::to_string(kChannels));
        args.push_back("-acodec");
        args.push_back("pcm_s16le");
        args.push_back("pipe:3");
    }
    args.push_back("-progress");
    args.push_back("pipe:2");
    args.push_back("-nostats");
    return args;
}

int64_t media_duration(const std::string &path) {
    const Capture capture = run_capture({tool_path("STREAMPLAYER_FFPROBE", "ffprobe"), "-v", "error",
                                         "-show_entries", "format=duration", "-of",
                                         "default=nw=1:nk=1", path},
                                        8000);
    if(capture.status != 0) return 0;
    try {
        return int64_t(std::llround(std::stod(trim(capture.out)) * 10000000.0));
    } catch(...) { return 0; }
}

bool media_has_audio(const std::string &path) {
    const Capture capture = run_capture({tool_path("STREAMPLAYER_FFPROBE", "ffprobe"), "-v", "error",
                                         "-select_streams", "a:0", "-show_entries",
                                         "stream=codec_type", "-of", "default=nw=1:nk=1", path},
                                        8000);
    // 只有「ffprobe 确实跑成了、且一个音频流都没报」才算没有音轨。它压根起不来(设备上
    // 没这个程序)时输出同样是空的,那不能当成没音轨 —— 否则好好的有声视频会静音播放。
    return !(capture.status == 0 && trim(capture.out).empty());
}

std::string local_subtitle(const std::string &media_path) {
    namespace fs = std::filesystem;
    const fs::path media(media_path);
    // 同目录 + 同主名(media.stem() 已经去掉扩展名)。
    const std::string stem = (media.parent_path() / media.stem()).string();
    // 共享里的文件名大小写什么样都有,所以两种都试。
    for(const char *ext : {".vtt", ".VTT", ".srt", ".SRT"}) {
        std::ifstream file(stem + ext, std::ios::binary);
        if(!file) continue;
        std::string body;
        char buffer[4096];
        while(file && body.size() < (1u << 20)) {
            file.read(buffer, sizeof buffer);
            body.append(buffer, (size_t)file.gcount());
        }
        if(!body.empty()) return body;
    }
    return std::string();
}

Player::~Player() {
    stop();
}

std::string Player::start(const PlaybackSource &source) {
    stop();
    source_ = source;
    duration_ = source.duration;
    has_audio_ = true;
    if(source_.local) {
        if(duration_ <= 0) duration_ = media_duration(source_.url);
        has_audio_ = media_has_audio(source_.url);
    }
    software_retried_ = false;
    hardware_decode_ = hardware_decoder();
    error_.clear();

    // 声卡。开不出来也照样放:音频线程会把管道抽干并按实时速度睡,画面不受影响。
    const char *configured = getenv("STREAMPLAYER_ALSA_DEV");
    std::string device;
    if(configured && *configured) {
        if(std::string(configured) != "none") device = configured;
    } else {
        device = alsa_uac_pcm(0, true);
    }
    if(has_audio_ && !device.empty() && !pcm_.is_open() &&
       !pcm_.open(device.c_str(), true, kRate, kChannels, kBufferMs))
        std::fprintf(stderr, "[player] 声卡打不开(%s),这次只放画面\n", device.c_str());

    launch(source_, hardware_decode_, has_audio_);
    return error_;
}

void Player::stop() {
    stop_.store(true);
    if(pid_ > 0) {
        kill(pid_, SIGCONT);
        kill(pid_, SIGKILL);
        waitpid(pid_, nullptr, 0);
        pid_ = -1;
    }
    interruptible_sleep(0ms);  // 把可能正在配速/等声卡的两条线程叫醒
    if(video_thread_.joinable()) video_thread_.join();
    if(audio_thread_.joinable()) audio_thread_.join();
    close_pipes();
    if(pcm_.is_open()) {
        pcm_.drain();
        pcm_.close();
    }
    launched_ = false;
    ended_ = false;
    have_position_ = false;
    error_.clear();
}

std::string Player::seek(int64_t ticks) {
    if(!source_.local) return "只有本地文件能就地跳转";
    PlaybackSource target = source_;
    target.start = std::max<int64_t>(0, ticks);
    return start(target);
}

void Player::set_paused(bool paused) {
    if(paused == paused_.load()) return;
    paused_.store(paused);
    if(pid_ > 0) kill(pid_, paused ? SIGSTOP : SIGCONT);
}

void Player::set_volume(int percent) {
    volume_.store(std::clamp(percent, 0, 100));
}

bool Player::tick() {
    bool fresh = false;
    {
        std::lock_guard<std::mutex> lock(frame_mutex_);
        if(fresh_.load()) {
            fresh_.store(false);
            std::swap(shared_, front_);
            front_w_ = shared_w_;
            front_h_ = shared_h_;
            front_an_ = shared_an_;
            front_ad_ = shared_ad_;
            front_ok_ = true;
            fresh = true;
        }
    }
    drain_progress();
    if(pid_ > 0) {
        int status = 0;
        if(waitpid(pid_, &status, WNOHANG) == pid_) {
            child_status_ = status;
            pid_ = -1;
            // 收完最后一段。ffmpeg 是在退出前才写下收尾那个 out_time + progress=end 块,
            // 上面那次 drain 常常还没看到它 —— 漏掉的这几百毫秒会让进度条永远差最后一格。
            // 这时写端已经关了,读到底就是全部。
            drain_progress();
        }
    }
    if(launched_ && pid_ < 0 && video_done_.load() && audio_done_.load() && !ended_) {
        if(error_.empty()) {
            const bool clean = WIFEXITED(child_status_) && WEXITSTATUS(child_status_) == 0;
            if(!clean) {
                // 一帧都没出就死了:最常见的是 h264_v4l2m2m 在这台机器上不认这路流。
                // 退到软解重来一次(这一轮不结束,等下一轮的结果)。
                if(frames_.load() == 0 && relaunch_software()) return fresh;
                error_ = thread_error();
                if(error_.empty())
                    error_ = log_tail_.empty()
                                 ? ("ffmpeg 退出码 " +
                                    std::to_string(WIFEXITED(child_status_)
                                                       ? WEXITSTATUS(child_status_)
                                                       : -1))
                                 : log_tail_;
            } else if(frames_.load() == 0 && !progress_end_) {
                error_ = "没有解出任何画面";
            }
        }
        // 正常放完:把还压在声卡环里的尾音放完再交还。stop() 走 DROP,不会等。
        if(error_.empty() && pcm_.is_open()) pcm_.drain();
        ended_ = true;
    }
    return fresh;
}

bool Player::frame(const uint32_t **pixels, int *width, int *height, int *aspect_n,
                   int *aspect_d) const {
    if(!front_ok_ || front_.empty()) return false;
    *pixels = front_.data();
    *width = front_w_;
    *height = front_h_;
    *aspect_n = front_an_;
    *aspect_d = front_ad_;
    return true;
}

void Player::launch(const PlaybackSource &source, bool hardware_decode, bool audio) {
    close_pipes();
    launched_ = false;
    stop_.store(false);
    has_audio_ = audio;
    hardware_decode_ = hardware_decode;
    {
        std::lock_guard<std::mutex> lock(error_mutex_);
        thread_error_.clear();
    }
    // 子进程和两条线程都还没起来,先当「已经结束」,起不来时 tick() 才收得了尾。
    video_done_.store(true);
    audio_done_.store(true);
    child_status_ = 0;
    progress_end_ = false;
    progress_buffer_.clear();
    log_tail_.clear();
    frames_.store(0);
    fresh_.store(false);
    timeline_.reset(source.start, duration_);
    // -progress 的 out_time 是「相对本路输出起点」的秒数,本来就是从 0 数的(ffmpeg 不给
    // 输出加 -copyts 就会把时间戳归一化到 0 附近)。所以基准是 0,而不是「第一个采样」——
    // 让它去猜,进度条会凭空少掉开头那 0.5 秒(第一份报告才写下 out_time)。
    timeline_.set_origin(0.0);
    position_ = source.start;
    have_position_ = false;
    {
        std::lock_guard<std::mutex> lock(frame_mutex_);
        shared_.clear();
        front_.clear();
        front_ok_ = false;
    }

    int video[2] = {-1, -1}, progress[2] = {-1, -1}, sound[2] = {-1, -1};
    const bool piped = pipe2(video, O_CLOEXEC) == 0 && pipe2(progress, O_CLOEXEC) == 0 &&
                       (!audio || pipe2(sound, O_CLOEXEC) == 0);
    if(!piped) {
        close_pipes();
        for(int fd : {video[0], video[1], progress[0], progress[1], sound[0], sound[1]})
            if(fd >= 0) close(fd);
        error_ = "无法建立播放管道";
        return;
    }
    fcntl(video[0], F_SETPIPE_SZ, int(kVideoPipeBytes));

    const std::vector<std::string> args = player_command(source, hardware_decode, audio);
    const pid_t parent = getpid();
    const pid_t child = fork();
    if(child == 0) {
        const int devnull = open("/dev/null", O_RDWR);
        dup2(devnull, 0);
        dup2(video[1], 1);
        dup2(progress[1], 2);
        if(audio) dup2(sound[1], 3);
        // 0..3 就是 ffmpeg 要的全部;4 往上全是我们自己的 fd(evdev/fb/声卡/管道)。
        long maxfd = sysconf(_SC_OPEN_MAX);
        if(maxfd < 0 || maxfd > 4096) maxfd = 4096;
        for(int fd = audio ? 4 : 3; fd < (int)maxfd; ++fd) close(fd);
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        if(getppid() != parent) _exit(1);
        std::vector<char *> av;
        for(const auto &s : args) av.push_back(const_cast<char *>(s.c_str()));
        av.push_back(nullptr);
        execvp(av[0], av.data());
        _exit(127);
    }
    // 父进程只留读端 —— 写端留一份在自己手里的话,子进程死了管道也不会 EOF。
    close(video[1]);
    close(progress[1]);
    if(audio) close(sound[1]);
    if(child < 0) {
        close(video[0]);
        close(progress[0]);
        if(audio) close(sound[0]);
        error_ = "无法启动 ffmpeg";
        return;
    }
    pid_ = child;
    launched_ = true;
    video_fd_ = video[0];
    progress_fd_ = progress[0];
    fcntl(progress_fd_, F_SETFL, O_NONBLOCK);
    audio_fd_ = audio ? sound[0] : -1;
    if(paused_.load()) kill(pid_, SIGSTOP);
    pace_start_ = std::chrono::steady_clock::now();
    video_done_.store(false);
    video_thread_ = std::thread([this] { video_loop(); });
    if(audio) {
        audio_done_.store(false);
        audio_thread_ = std::thread([this] { audio_loop(); });
    }
}

bool Player::relaunch_software() {
    if(!hardware_decode_ || software_retried_) return false;
    software_retried_ = true;
    if(video_thread_.joinable()) video_thread_.join();
    if(audio_thread_.joinable()) audio_thread_.join();
    std::fprintf(stderr, "[player] 硬解起播失败,退到软解重来\n");
    launch(source_, false, has_audio_);
    return true;
}

void Player::video_loop() {
    Y4mReader reader;
    std::vector<uint8_t> chunk(kVideoChunk);
    while(!stop_.load()) {
        const ssize_t n = read(video_fd_, chunk.data(), chunk.size());
        if(n == 0) break;
        if(n < 0) {
            if(errno == EINTR) continue;
            set_thread_error(std::string("读取视频管道失败: ") + strerror(errno));
            break;
        }
        const bool ok = reader.feed(
            chunk.data(), size_t(n),
            [this, &reader](const uint32_t *rgb, int width, int height, int aspect_n, int aspect_d) {
                // 没有音轨就没有 ALSA 那个节拍器,自己按帧率等,否则会全速放完。
                if(!has_audio_) {
                    const int num = reader.fps_num(), den = reader.fps_den();
                    if(num > 0 && den > 0) {
                        const auto offset = std::chrono::nanoseconds(int64_t(frames_.load()) *
                                                                     1000000000LL * den / num);
                        const auto target = pace_start_ + offset;
                        const auto now = std::chrono::steady_clock::now();
                        if(target > now) interruptible_sleep(target - now);
                    }
                }
                const size_t pixels = size_t(width) * size_t(height);
                std::lock_guard<std::mutex> lock(frame_mutex_);
                shared_.resize(pixels);
                std::memcpy(shared_.data(), rgb, pixels * sizeof(uint32_t));
                shared_w_ = width;
                shared_h_ = height;
                shared_an_ = aspect_n;
                shared_ad_ = aspect_d;
                fresh_.store(true);
                frames_.fetch_add(1);
            });
        if(!ok) {
            set_thread_error(reader.error());
            break;
        }
    }
    video_done_.store(true);
}

void Player::audio_loop() {
    std::vector<int16_t> buffer(kAudioFrames * kChannels);
    while(!stop_.load()) {
        const ssize_t n = read(audio_fd_, buffer.data(), buffer.size() * sizeof(int16_t));
        if(n == 0) break;
        if(n < 0) {
            if(errno == EINTR) continue;
            set_thread_error(std::string("读取音频管道失败: ") + strerror(errno));
            break;
        }
        const size_t samples = size_t(n) / sizeof(int16_t);
        const int gain = volume_.load();
        if(gain < 100)
            for(size_t i = 0; i < samples; ++i)
                buffer[i] = int16_t(std::clamp(buffer[i] * gain / 100, -32768, 32767));
        if(pcm_.is_open()) {
            const char *bytes = reinterpret_cast<const char *>(buffer.data());
            const size_t total = samples * sizeof(int16_t);
            size_t done = 0;
            while(done < total && !stop_.load()) {
                const long written = pcm_.write(bytes + done, total - done);
                if(written <= 0) break;
                done += size_t(written);
            }
        } else {
            // 声卡没打开也得把管道抽干(否则 ffmpeg 会卡在「音频写不出去」),而且
            // 要按实时速度睡 —— 不然这一段会全速跑完,画面跟着一起飞。
            interruptible_sleep(std::chrono::nanoseconds(int64_t(samples) * 1000000000LL / kRate));
        }
    }
    audio_done_.store(true);
}

void Player::drain_progress() {
    if(progress_fd_ < 0) return;
    char buffer[4096];
    for(;;) {
        const ssize_t n = read(progress_fd_, buffer, sizeof buffer);
        if(n <= 0) break;
        progress_buffer_.append(buffer, size_t(n));
        size_t newline;
        while((newline = progress_buffer_.find('\n')) != std::string::npos) {
            handle_progress_line(progress_buffer_.substr(0, newline));
            progress_buffer_.erase(0, newline + 1);
        }
        if(progress_buffer_.size() > 8192) progress_buffer_.clear();
    }
}

void Player::handle_progress_line(const std::string &line) {
    if(line.rfind("out_time_us=", 0) == 0) {
        try {
            const int64_t micros = std::stoll(line.substr(12));
            if(micros >= 0 && timeline_.update(double(micros) / 1000000.0)) {
                position_ = timeline_.ticks();
                have_position_ = true;
            }
        } catch(...) {}
    } else if(line.rfind("progress=", 0) == 0) {
        if(line == "progress=end") progress_end_ = true;
    } else if(!line.empty() && !progress_key(line)) {
        // -loglevel error 的报错也混在这条管道里,留最后一行,失败时给界面看。
        log_tail_ = line;
        std::fprintf(stderr, "[ffmpeg] %.200s\n", line.c_str());
    }
}

void Player::close_pipes() {
    if(video_fd_ >= 0) close(video_fd_);
    if(audio_fd_ >= 0) close(audio_fd_);
    if(progress_fd_ >= 0) close(progress_fd_);
    video_fd_ = audio_fd_ = progress_fd_ = -1;
}

void Player::interruptible_sleep(std::chrono::steady_clock::duration duration) {
    std::unique_lock<std::mutex> lock(wait_mutex_);
    wait_cv_.wait_for(lock, duration, [this] { return stop_.load(); });
}

void Player::set_thread_error(const std::string &message) {
    std::lock_guard<std::mutex> lock(error_mutex_);
    if(thread_error_.empty()) thread_error_ = message;
}

std::string Player::thread_error() {
    std::lock_guard<std::mutex> lock(error_mutex_);
    return thread_error_;
}
