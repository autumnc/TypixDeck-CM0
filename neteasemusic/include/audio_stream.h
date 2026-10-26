#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

// 音频解码。一个 Decoder 接口两条实现:
//   文件版 —— 整首已经在盘上(本地曲库、播放缓存命中)。
//   流式版 —— 字节还在路上,读不到就等(见 StreamFile)。
//
// 这一层不碰 ALSA / LVGL / HTTP,所以能单独编出来跑(见 tools 里那份等价测试的
// 构建方式):重采样、增益、EQ 和播放线程都留在 player.cpp。
namespace audio {

class Decoder {
public:
    virtual ~Decoder() = default;
    virtual int channels() const = 0;
    virtual int rate() const = 0;
    // 总帧数,拿不到就 0(mp3 没有 Xing 头时就是这样;流式一律 0)。
    virtual int64_t total_frames() const = 0;
    // 读交错 S16。返回读到的帧数,0 = 到底了。流式版会阻塞等数据。
    virtual size_t read(short *out, size_t frames) = 0;
    // 跳到第 frame 帧(源采样率)。返回 false = 这个解码器不支持/跳不过去,
    // 调用方退回去逐块解码丢弃。只在起播前调一次(见 player 的 start_ms)。
    virtual bool seek_to_frame(int64_t frame) {
        (void)frame;
        return false;
    }
};

// 这份文件的开头是不是 "fLaC"。看真实文件头,不看后缀 —— 无损档(999k)碰上没有
// 无损源的歌,CDN 是回 mp3 的;本地曲库里把 flac 改名成 .mp3 的也不少。
bool looks_like_flac(const std::string &path);

// 打开整首已经在盘上的音频。挑不出解码器时返回 nullptr。
std::unique_ptr<Decoder> make_file_decoder(const std::string &path);

// 边下边读的字节源。播放的字节流就是那份要落盘的缓存文件,不是另开一块内存缓冲 ——
// 一份数据同时当播放源和缓存,下完改名后下次直接命中。
//
// 写用裸 write、读用 pread(自己记游标):都不做用户态缓冲,所以写进去的字节马上
// 读得到,而 dr_flac 回头读 SEEKTABLE 需要的那种任意偏移读也不在话下。
class StreamFile {
public:
    // 建文件并开好读写两端。失败原因写进 err。
    static std::shared_ptr<StreamFile> create(const std::string &path, std::string &err);
    ~StreamFile();

    // ── 下载线程 ──
    // 落盘并发布进度。返回 false = 写不下去了(磁盘满),调用方应当 fail()。
    bool write(const char *data, size_t length);
    // 写完之后、改名之前落盘。断电时不会留下「改名成功但内容还是空的」那种缓存 ——
    // 那种文件后面会被当成完整缓存一直命中,表现是这首歌永远放不出来。
    bool sync();
    // 正常下完。之后读方读完剩下的就会看到「到头了」。
    void finish();
    // 断了(网络/取消/写盘)。原因留给读方当失败理由。
    void fail(const std::string &reason);

    // ── 解码线程 ──
    // 空 = 正常收完;非空 = 流的失败原因。
    std::string error();
    // 等到 pos 之后有数据(或流结束),给多少算多少;只有真到头才返回 0。
    size_t read(char *out, size_t length);
    // 填满 length,或者真到头为止 —— dr_flac 的 read 回调要这个语义:它把短读
    // 当成 EOF。
    size_t fill(char *out, size_t length);
    // 跳到绝对偏移,必要时等下载跟上。dr_flac 的 seek 回调落到这里。
    bool seek(size_t offset);
    // 上次取走之后有没有哪次读等过数据,顺便清掉这个标记。解码线程自己看(它就是
    // 读的那条线),拿来报「缓冲中」。
    //
    // 是「有没有等过」而不是「上次读等没等」:dr_flac 的 read 回调要求填满,一次
    // fill 里会读好几回,只看最后一次的话,中途那一下断供就被后面几次读盖掉了 ——
    // 表现是 FLAC 明明卡了却不显示「缓冲中」。
    bool take_waited();

private:
    StreamFile(int write_fd, int read_fd);

    // 谓词跑完就知道这次有没有真阻塞过,等过就把 waited_ 粘上。
    size_t available(std::unique_lock<std::mutex> &lock);

    int write_fd_ = -1;
    int read_fd_ = -1;
    size_t pos_ = 0;
    std::atomic<size_t> written{0};
    bool done_ = false;
    std::string error_;
    bool waited_ = false;
    std::mutex mutex_;
    std::condition_variable cv_;
};

// 等到头几个字节,按文件头挑流式解码器(mp3 会跳过开头的 ID3v2 标签,标签体里
// 出现假同步头是常事)。挑不出来返回 nullptr,原因在 stream->error()。
std::unique_ptr<Decoder> open_stream_decoder(std::shared_ptr<StreamFile> stream);

}  // namespace audio
