#include "audio_stream.h"

#include "minimp3/minimp3_ex.h"
#include "dr_libs/dr_flac.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

namespace audio {

namespace {

// ── 文件版解码器 ────────────────────────────────────────────────────────────

class Mp3Decoder : public Decoder {
public:
    ~Mp3Decoder() override {
        if(opened_) mp3dec_ex_close(&dec_);
    }

    bool open(const std::string &path) {
        // flags 给 0:不为了算时长整盘扫一遍。Xing/Info 头里有帧数的话照样能读到
        // dec_.samples,没有就算了 —— 时长拿不到不影响播放。
        // MP3D_SEEK_TO_SAMPLE 只是打开 mp3dec_ex_seek 的按样本跳转语义,不改扫描行为。
        if(mp3dec_ex_open(&dec_, path.c_str(), MP3D_SEEK_TO_SAMPLE) != 0) return false;
        opened_ = true;
        return dec_.info.hz > 0 && dec_.info.channels > 0;
    }

    int channels() const override { return dec_.info.channels; }
    int rate() const override { return dec_.info.hz; }
    int64_t total_frames() const override {
        if(dec_.info.channels <= 0) return 0;
        return (int64_t)(dec_.samples / (uint64_t)dec_.info.channels);
    }

    size_t read(short *out, size_t frames) override {
        if(dec_.info.channels <= 0) return 0;
        const size_t got = mp3dec_ex_read(&dec_, out, frames * (size_t)dec_.info.channels);
        return got / (size_t)dec_.info.channels;
    }

    // mp3dec_ex_seek 的位置是交错样本数,不是帧数。
    bool seek_to_frame(int64_t frame) override {
        if(dec_.info.channels <= 0 || frame < 0) return false;
        return mp3dec_ex_seek(&dec_, (uint64_t)frame * (uint64_t)dec_.info.channels) == 0;
    }

private:
    mp3dec_ex_t dec_{};
    bool opened_ = false;
};

class FlacDecoder : public Decoder {
public:
    ~FlacDecoder() override {
        if(flac_) drflac_close(flac_);
    }

    bool open(const std::string &path) {
        flac_ = drflac_open_file(path.c_str(), nullptr);
        return flac_ != nullptr && flac_->channels > 0 && flac_->sampleRate > 0;
    }

    int channels() const override { return (int)flac_->channels; }
    int rate() const override { return (int)flac_->sampleRate; }
    int64_t total_frames() const override { return (int64_t)flac_->totalPCMFrameCount; }

    size_t read(short *out, size_t frames) override {
        return (size_t)drflac_read_pcm_frames_s16(flac_, (drflac_uint64)frames, out);
    }

    bool seek_to_frame(int64_t frame) override {
        if(frame < 0) return false;
        return drflac_seek_to_pcm_frame(flac_, (drflac_uint64)frame) == DRFLAC_TRUE;
    }

private:
    drflac *flac_ = nullptr;
};

// 一批从流里拉的字节数。约 400ms 的 320k 音频 —— 小于这个数解码器没得挑,大了
// 起播就慢。
constexpr size_t kStreamChunk = 16 * 1024;

// 喂给 mp3dec_decode_frame 之前缓冲至少要攒到的长度。它的快路径(缓冲区首个头
// 和上一帧的头一致)要求后面还能看见下一帧的头,而 mp3 单帧最长 1441 字节 ——
// 少于这个数就走慢路径,而慢路径会把内部比特池 memset 掉,听起来是每帧一次爆音。
constexpr size_t kFrameWindow = 3000;

// ── 流式 mp3 ────────────────────────────────────────────────────────────────
// minimp3 的两个 ex 接口都不能用于流:ex_open() 整文件 mmap(长度开时就定死),
// ex_open_cb() 在打开时扫完整条流建索引。只能自己拿 mp3dec_decode_frame 喂。
//
// 喂法有两条必须守住的规矩(都是 minimp3 的内部状态决定的,不看源码看不出来):
//   1. 游标只按 info.frame_bytes 前进 —— 每次都从帧边界喂,dec_ 里的比特池才不会被
//      冲掉。hdr_compare 只比版本/层/采样率,不比码率,所以 VBR 也一样稳。
//   2. 缓冲短于 kFrameWindow 时先补数据再解,别让它走慢路径。
//
// 与文件版的唯一差别: ex 接口会按 Xing/LAME 头砍掉开头的编码器延迟和尾巴的补零
// (mp3dec_ex_read_frame 里的 to_skip / detected_samples),裸帧解码拿不到这个信息,
// 所以流式会多放开头约 50ms 的编码器 priming 和尾部约 20ms 补零。内容其余部分
// 逐字节一致(已用等价测试验证过 CBR/VBR/有无 ID3 三种情况)。
class Mp3StreamDecoder : public Decoder {
public:
    explicit Mp3StreamDecoder(std::shared_ptr<StreamFile> stream) : stream_(std::move(stream)) {}

    bool open() {
        mp3dec_init(&dec_);
        return decode_one();  // 解出第一帧才知道采样率/声道
    }

    int channels() const override { return channels_; }
    int rate() const override { return rate_; }
    int64_t total_frames() const override { return 0; }  // 流式不知道时长

    size_t read(short *out, size_t frames) override {
        size_t done = 0;
        while(done < frames) {
            if(pcm_pos_ >= pcm_frames_) {
                if(!decode_one()) break;
                pcm_pos_ = 0;
            }
            const size_t take = std::min(pcm_frames_ - pcm_pos_, frames - done);
            std::memcpy(out + done * (size_t)channels_, pcm_ + pcm_pos_ * (size_t)channels_,
                        take * (size_t)channels_ * sizeof(short));
            pcm_pos_ += take;
            done += take;
        }
        return done;
    }

private:
    size_t avail() const { return buf_.size() - pos_; }

    // 再拉一批。返回 false = 流到头了(正常收完或者断了)。
    bool refill() {
        if(pos_ > 0) {
            buf_.erase(buf_.begin(), buf_.begin() + (ptrdiff_t)pos_);
            pos_ = 0;
        }
        char chunk[kStreamChunk];
        const size_t got = stream_->read(chunk, sizeof chunk);
        if(got == 0) {
            at_end_ = true;
            return false;
        }
        buf_.insert(buf_.end(), chunk, chunk + got);
        return true;
    }

    // 解出下一帧。返回 false = 真的到头了。
    bool decode_one() {
        for(;;) {
            if(avail() == 0) {
                if(at_end_ || !refill()) return false;
                continue;
            }
            if(avail() < kFrameWindow && !at_end_ && !refill()) continue;

            mp3dec_frame_info_t info;
            std::memset(&info, 0, sizeof info);
            const size_t start = pos_;
            const int samples =
                mp3dec_decode_frame(&dec_, buf_.data() + pos_, (int)avail(), pcm_, &info);
            if(samples > 0) {
                pos_ = start + (size_t)info.frame_bytes;
                channels_ = info.channels;
                rate_ = info.hz;
                pcm_frames_ = (size_t)samples;
                return true;
            }
            if((size_t)info.frame_bytes >= avail()) {
                // 这一批里一个完整帧都没有。留最后三个字节再丢 —— 帧头可能正好
                // 跨在这批数据的尾巴上,全丢了要等下一帧才恢复。
                if(at_end_) return false;
                pos_ = start + (avail() > 3 ? avail() - 3 : 0);
                refill();
                continue;
            }
            pos_ = start + (size_t)info.frame_bytes;  // 丢掉帧头前面的垃圾
            if(!at_end_ && avail() < kFrameWindow) refill();
        }
    }

    std::shared_ptr<StreamFile> stream_;
    mp3dec_t dec_{};
    std::vector<uint8_t> buf_;
    size_t pos_ = 0;
    bool at_end_ = false;
    short pcm_[MINIMP3_MAX_SAMPLES_PER_FRAME] = {0};
    size_t pcm_frames_ = 0;
    size_t pcm_pos_ = 0;
    int channels_ = 0;
    int rate_ = 0;
};

// ── 流式 flac ───────────────────────────────────────────────────────────────

class FlacStreamDecoder : public Decoder {
public:
    explicit FlacStreamDecoder(std::shared_ptr<StreamFile> stream) : stream_(std::move(stream)) {}
    ~FlacStreamDecoder() override {
        if(flac_) drflac_close(flac_);
    }

    bool open() {
        flac_ = drflac_open(&FlacStreamDecoder::on_read, &FlacStreamDecoder::on_seek, nullptr,
                            this, nullptr);
        return flac_ != nullptr && flac_->channels > 0 && flac_->sampleRate > 0;
    }

    int channels() const override { return (int)flac_->channels; }
    int rate() const override { return (int)flac_->sampleRate; }
    int64_t total_frames() const override { return (int64_t)flac_->totalPCMFrameCount; }

    size_t read(short *out, size_t frames) override {
        return (size_t)drflac_read_pcm_frames_s16(flac_, (drflac_uint64)frames, out);
    }

    // 有 SEEKTABLE 就走表;没有的话 dr_flac 自己从开头解到目标帧,比在
    // player 那边逐块解码丢弃省掉重采样/EQ/音量那几道。
    bool seek_to_frame(int64_t frame) override {
        if(frame < 0) return false;
        return drflac_seek_to_pcm_frame(flac_, (drflac_uint64)frame) == DRFLAC_TRUE;
    }

private:
    // dr_flac 把「没填满」当流到头,所以这里要么填满要么真到头。
    static size_t on_read(void *user, void *out, size_t bytes) {
        return ((FlacStreamDecoder *)user)->stream_->fill((char *)out, bytes);
    }

    // 它读完元数据会回头读 SEEKTABLE(dr_flac.h 里 seektablePos 那一段),所以这里
    // 必须能按绝对偏移读 —— pread 干这个正好。相对偏移只有跳 ID3 标签时才会用,
    // 而流开头是 "fLaC" 才轮得到我们,不会走到那条路。
    static drflac_bool32 on_seek(void *user, int offset, drflac_seek_origin origin) {
        if(origin != DRFLAC_SEEK_SET || offset < 0) return DRFLAC_FALSE;
        return ((FlacStreamDecoder *)user)->stream_->seek((size_t)offset) ? DRFLAC_TRUE
                                                                         : DRFLAC_FALSE;
    }

    std::shared_ptr<StreamFile> stream_;
    drflac *flac_ = nullptr;
};

// ID3v2 标签长度(含头尾),从标签头算;不是 ID3v2 就返回 0。
size_t id3v2_size(const char head[10]) {
    if(std::memcmp(head, "ID3", 3) != 0) return 0;
    const size_t body = ((size_t)(head[6] & 0x7f) << 21) | ((size_t)(head[7] & 0x7f) << 14) |
                        ((size_t)(head[8] & 0x7f) << 7) | (size_t)(head[9] & 0x7f);
    return 10 + body + ((head[5] & 0x10) ? 10 : 0);  // 0x10 = 后面还跟一个 footer
}

}  // namespace

bool looks_like_flac(const std::string &path) {
    FILE *file = fopen(path.c_str(), "rb");
    if(file == nullptr) return false;
    unsigned char head[4] = {0};
    const size_t n = fread(head, 1, sizeof head, file);
    fclose(file);
    return n == 4 && memcmp(head, "fLaC", 4) == 0;
}

std::unique_ptr<Decoder> make_file_decoder(const std::string &path) {
    const bool flac_first = looks_like_flac(path);
    for(int pass = 0; pass < 2; pass++) {
        std::unique_ptr<Decoder> decoder;
        if(flac_first == (pass == 0)) {
            auto flac = std::make_unique<FlacDecoder>();
            if(flac->open(path)) decoder = std::move(flac);
        } else {
            auto mp3 = std::make_unique<Mp3Decoder>();
            if(mp3->open(path)) decoder = std::move(mp3);
        }
        if(decoder) return decoder;
    }
    return nullptr;
}

// ── StreamFile ──────────────────────────────────────────────────────────────

StreamFile::StreamFile(int write_fd, int read_fd) : write_fd_(write_fd), read_fd_(read_fd) {}

StreamFile::~StreamFile() {
    if(write_fd_ >= 0) ::close(write_fd_);
    if(read_fd_ >= 0) ::close(read_fd_);
}

std::shared_ptr<StreamFile> StreamFile::create(const std::string &path, std::string &err) {
    const int write_fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if(write_fd < 0) {
        err = "无法创建播放缓存文件";
        return nullptr;
    }
    const int read_fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if(read_fd < 0) {
        ::close(write_fd);
        err = "无法打开播放缓存文件";
        return nullptr;
    }
    return std::shared_ptr<StreamFile>(new StreamFile(write_fd, read_fd));
}

bool StreamFile::write(const char *data, size_t length) {
    size_t done = 0;
    while(done < length) {
        const ssize_t n = ::write(write_fd_, data + done, length - done);
        if(n > 0) {
            done += (size_t)n;
            continue;
        }
        if(n < 0 && errno == EINTR) continue;
        return false;
    }
    // 写完才发布:读方看到 written 涨了,那几个字节就一定在页缓存里了。
    {
        std::lock_guard<std::mutex> lock(mutex_);
        written += length;
    }
    cv_.notify_all();
    return true;
}

bool StreamFile::sync() {
    // 只有下载线程会调,而且是在它停止写之后,所以不和 write 抢锁。
    return write_fd_ >= 0 && ::fsync(write_fd_) == 0;
}

void StreamFile::finish() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        done_ = true;
    }
    cv_.notify_all();
}

void StreamFile::fail(const std::string &reason) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if(error_.empty()) error_ = reason;
    }
    cv_.notify_all();
}

std::string StreamFile::error() {
    std::lock_guard<std::mutex> lock(mutex_);
    return error_;
}

size_t StreamFile::available(std::unique_lock<std::mutex> &lock) {
    bool blocked = false;
    cv_.wait(lock, [this, &blocked] {
        if(written.load() > pos_) return true;
        if(done_ || !error_.empty()) return true;
        blocked = true;
        return false;
    });
    // 一次 fill 里可能读好几回,只要有一回等过就把标记粘住,等 take_waited() 来取。
    if(blocked) waited_ = true;
    const size_t have = written.load();
    return have > pos_ ? have - pos_ : 0;
}

bool StreamFile::take_waited() {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool waited = waited_;
    waited_ = false;
    return waited;
}

size_t StreamFile::read(char *out, size_t length) {
    std::unique_lock<std::mutex> lock(mutex_);
    const size_t have = available(lock);
    if(have == 0) return 0;
    const size_t want = std::min(length, have);
    const off_t offset = (off_t)pos_;
    lock.unlock();
    const ssize_t n = ::pread(read_fd_, out, want, offset);
    if(n <= 0) {
        fail("读取播放缓存失败");
        return 0;
    }
    lock.lock();
    pos_ += (size_t)n;
    return (size_t)n;
}

size_t StreamFile::fill(char *out, size_t length) {
    size_t done = 0;
    while(done < length) {
        const size_t n = read(out + done, length - done);
        if(n == 0) break;
        done += n;
    }
    return done;
}

bool StreamFile::seek(size_t offset) {
    std::unique_lock<std::mutex> lock(mutex_);
    if(offset > written.load()) {
        waited_ = true;
        cv_.wait(lock, [this, offset] {
            return written.load() >= offset || done_ || !error_.empty();
        });
        if(offset > written.load()) return false;  // 流到不了那儿
    }
    pos_ = offset;
    return true;
}

std::unique_ptr<Decoder> open_stream_decoder(std::shared_ptr<StreamFile> stream) {
    char head[10] = {0};
    const size_t got = stream->fill(head, sizeof head);
    if(got < 4) return nullptr;  // 流太短/断了,原因在 stream->error()

    if(std::memcmp(head, "fLaC", 4) == 0) {
        if(!stream->seek(0)) return nullptr;
        auto flac = std::make_unique<FlacStreamDecoder>(stream);
        return flac->open() ? std::move(flac) : nullptr;
    }

    // mp3:跳过开头的 ID3v2 标签。标签体里(封面那种二进制)出现假的帧同步是常事,
    // 不跳的话 minimp3 会从标签中间开始解 —— 文件版那条路也是这么跳的。
    size_t start = 0;
    if(got >= 10) start = id3v2_size(head);
    if(!stream->seek(start)) return nullptr;
    auto mp3 = std::make_unique<Mp3StreamDecoder>(stream);
    return mp3->open() ? std::move(mp3) : nullptr;
}

}  // namespace audio
