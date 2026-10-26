#pragma once
#include "net.h"
#include "stream_options.h"
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

// 一次播放的完整句柄:ffmpeg 要喂的 URL、要上报的 item/session、时长与起点、字幕轨。
struct Playback {
    std::string url, item, source, session;
    int64_t duration = 0, start = 0;
    StreamOptions options;
    std::vector<SubtitleTrack> subtitles;
};

// Emby/Jellyfin API 流程。相对上游的改动只在与 C1 Max 硬件绑定的常量上
// (DeviceId/Device、转码尺寸/码率/采样率),API 路径与请求体保持一字不差。
class MediaClient {
public:
    Json config = Json::object();

    // 读 $HOME/.typix-streamplayer/config.json。没有/坏了就留空(config 为空对象,
    // ready() 为 false → UI 进 Setup)。**上游有个 default_server() 兜底**,但那些
    // 公益服地址已全部失效,这里删掉。
    void load();
    void login(const std::string &base, const std::string &user, const std::string &password,
               const std::string &type);
    bool ready() const;

    Json libraries();
    Json items(const std::string &parent, int start = 0, int limit = 18);
    Playback playback(const std::string &id, int64_t start = 0, StreamOptions options = {});

    std::string fetch(const std::string &url, const std::atomic<bool> *cancel = nullptr);
    std::string subtitle(const Playback &p, int track, const std::string &format, int64_t start,
                         int64_t end, const std::atomic<bool> *cancel = nullptr);
    std::string poster(const std::string &id);
    void report(const Playback &p, const std::string &event, int64_t ticks, bool paused = false);
    void stop_transcode(const Playback &p, const std::atomic<bool> *cancel = nullptr);

private:
    std::vector<std::string> headers() const;
    Json call(const std::string &method, const std::string &path, const Json &body = nullptr);
};
