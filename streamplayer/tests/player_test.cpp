// Player 的本机冒烟:真的起 ffmpeg 子进程,走「造一段 MPEG-TS → 播 → 收帧 → 看进度」。
// 完全不碰设备 —— 宿主上没有 h264_v4l2m2m(探测为假,自动软解),声卡用
// STREAMPLAYER_ALSA_DEV=none 关掉(音频线程退化成按实时速度睡)。
//
// 这一段是计划书里那条「本机 ffmpeg 冒烟」:验的是真命令行 + y4m 解帧 + 时间轴,
// 不是另抄一份命令拼装逻辑。
#include "player.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include <unistd.h>

static bool has(const std::vector<std::string> &args, const std::string &value) {
    return std::find(args.begin(), args.end(), value) != args.end();
}

static size_t index_of(const std::vector<std::string> &args, const std::string &value) {
    return size_t(std::find(args.begin(), args.end(), value) - args.begin());
}

static std::string make_ts(bool audio) {
    char path[] = "/tmp/streamplayer-smoke-XXXXXX.ts";
    const int fd = mkstemps(path, 3);
    assert(fd >= 0);
    close(fd);
    std::string command =
        "ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=320x240:rate=24 ";
    if(audio) command += "-f lavfi -i sine=frequency=440:sample_rate=48000 ";
    // 关键帧每 24 帧(1s)一个:ffmpeg 对 TS 的 -ss 只能跳到关键帧再丢帧,而默认的
    // -g 250 让这段 3s 的片子只剩开头一个关键帧 —— 那 `-ss 2` 会一帧都解不出来,
    // 这是素材的毛病,不是播放器的。真实片子都是 1~2s 一个 I 帧。
    command += "-t 3 -c:v libx264 -preset ultrafast -g 24 -keyint_min 24 -sc_threshold 0 "
               "-pix_fmt yuv420p ";
    if(audio) command += "-c:a aac -b:a 64k ";
    command += "-f mpegts '" + std::string(path) + "'";
    assert(system(command.c_str()) == 0);
    return path;
}

// 播到底,返回收到的帧数。
static int play_all(Player &player, int64_t *last_position) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    int frames = 0;
    while(!player.ended() && std::chrono::steady_clock::now() < deadline) {
        if(player.tick()) {
            const uint32_t *pixels = nullptr;
            int width = 0, height = 0, aspect_n = 0, aspect_d = 0;
            assert(player.frame(&pixels, &width, &height, &aspect_n, &aspect_d));
            assert(pixels != nullptr && width == 320 && height == 240);
            ++frames;
        }
        usleep(2000);
    }
    *last_position = player.position();
    return frames;
}

int main() {
    // 关掉声卡:宿主上多半没有 /dev/snd 或者不该被测试占用。
    setenv("STREAMPLAYER_ALSA_DEV", "none", 1);

    // 1) 命令行形状。不 fork 就能查,但查的是真正会执行的那条。
    {
        PlaybackSource remote;
        remote.url = "http://server:8096/Videos/1/stream.ts?api_key=x";
        const auto args = player_command(remote, true, true);
        assert(has(args, "-c:v") && has(args, "h264_v4l2m2m"));
        assert(has(args, "yuv4mpegpipe") && has(args, "pipe:1"));
        assert(has(args, "s16le") && has(args, "pipe:3"));
        assert(has(args, "-progress") && has(args, "pipe:2"));
        assert(has(args, "-nostats"));
        assert(!has(args, "-ss"));  // 服务端的起点在 URL 里,本地才用 -ss
        // -c:v 必须在 -i 前面 —— 放后面 ffmpeg 会当成「输出的编码器」,而我们的输出
        // 是裸 YUV,根本没有编码器这回事。
        assert(index_of(args, "h264_v4l2m2m") < index_of(args, "-i"));
        // 两个输出各自 map 自己那一路,顺序不能混(yuv4mpegpipe 不吃音轨)。
        assert(index_of(args, "0:v:0") < index_of(args, "yuv4mpegpipe"));
        assert(index_of(args, "yuv4mpegpipe") < index_of(args, "0:a:0"));
        assert(index_of(args, "0:a:0") < index_of(args, "s16le"));
    }
    {
        PlaybackSource local;
        local.url = "/mnt/share/movie.mkv";
        local.local = true;
        local.start = 25000000;  // 2.5s
        const auto args = player_command(local, false, false);
        assert(!has(args, "h264_v4l2m2m"));  // 软解
        assert(!has(args, "pipe:3") && !has(args, "0:a:0"));  // 没有音轨就别开音频输出
        const size_t ss = index_of(args, "-ss");
        assert(ss < args.size() && args[ss + 1] == "2.500");
        assert(ss < index_of(args, "-i"));  // 输入定位(快),不是输出定位
    }

    const std::string with_audio = make_ts(true);
    const std::string silent = make_ts(false);

    // 2) 有声源:帧要来、进度要走、时长要问出来。
    {
        PlaybackSource source;
        source.url = with_audio;
        source.local = true;
        Player player;
        assert(player.start(source).empty());
        assert(player.duration() > 25000000 && player.duration() < 35000000);  // ≈3s
        int64_t position = 0;
        const int frames = play_all(player, &position);
        assert(player.ended());
        assert(player.error().empty());
        assert(frames > 40);  // 3s @24fps = 72,允许丢帧
        assert(player.have_position());
        // 片长 3.02s —— 得真的走到尾巴上。少了半秒以内的都在说「收尾那份 -progress 丢了」。
        assert(position > 29000000 && position <= 32000000);
        assert(player.frames() >= uint64_t(frames));
        player.set_volume(50);
        assert(player.volume() == 50);
        player.set_paused(true);
        assert(player.paused());
        player.set_paused(false);
        assert(!player.paused());
    }

    // 3) 无声源:没有 ALSA 那个节拍器,靠帧率自己配速 —— 花的时间就该是片长本身,
    //    而不是「转多快放多快」。这条同时验了 ffprobe 判音轨和帧率配速。
    {
        PlaybackSource source;
        source.url = silent;
        source.local = true;
        Player player;
        const auto began = std::chrono::steady_clock::now();
        assert(player.start(source).empty());
        int64_t position = 0;
        const int frames = play_all(player, &position);
        const auto elapsed = std::chrono::steady_clock::now() - began;
        assert(player.ended());
        assert(player.error().empty());
        assert(frames > 40);
        assert(elapsed >= std::chrono::seconds(2));  // 全速跑的话这里连 1s 都用不到
        assert(player.have_position() && position > 29000000);  // 没有音轨也要有条走得完的进度
    }

    // 4) 本地文件 -ss 定位:起点从 2s 开始,而且进度条接着那个起点算。
    {
        PlaybackSource source;
        source.url = with_audio;
        source.local = true;
        source.start = 20000000;
        Player player;
        assert(player.start(source).empty());
        int64_t position = 0;
        play_all(player, &position);
        assert(player.ended());
        assert(player.error().empty());
        assert(player.have_position());
        // -ss 2s 之后只剩 1.02s。要 >2.9s 才说明「起点 2s 这个基准」和「后半段」都算对了:
        // 少了基准就只剩 1s 上下,丢了收尾那份就停在 2.8s 附近。
        assert(position > 29000000);
    }

    // 5) 同一时刻只放一路:再 start() 会把上一路收干净,不该有残留进程。
    {
        PlaybackSource source;
        source.url = with_audio;
        source.local = true;
        Player player;
        assert(player.start(source).empty());
        assert(player.start(source).empty());
        assert(player.playing());
        player.stop();
        assert(!player.playing());
        assert(!player.ended());
    }

    unlink(with_audio.c_str());
    unlink(silent.c_str());
    std::cout << "player: 命令行形状/有声播放/无声配速/-ss 定位/重复起播 全部通过\n";
    return 0;
}
