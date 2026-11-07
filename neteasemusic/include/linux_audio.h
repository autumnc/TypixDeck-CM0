#pragma once

#include <cstddef>
#include <string>

// 裸 ALSA(设备上没装 alsa-lib)。只覆盖一件事:以 48k / S16_LE / 立体声打开
// 一块 USB 声卡(板载 UAC 或外接小尾巴),往里写或往外读交错样本。
//
// 这套 ioctl 的坑见 struct snd_pcm_hw_params 上面那段注释。
class AlsaPcm {
public:
    AlsaPcm() = default;
    ~AlsaPcm();
    AlsaPcm(const AlsaPcm &) = delete;
    AlsaPcm &operator=(const AlsaPcm &) = delete;

    // dev 形如 "/dev/snd/pcmC0D0p"。playback=true 走放音,false 走录音。
    // buffer_ms 只对放音有意义:按住它能让「敲一下立刻响」,0 表示不约束(用驱动给的)。
    bool open(const char *dev, bool playback, int rate = 48000, int channels = 2,
              int buffer_ms = 0);
    void close();
    bool is_open() const { return fd_ >= 0; }

    // 返回实际字节数,<0 是 -errno。xrun(-EPIPE)会在内部 PREPARE+START 之后重来一次。
    long read(void *buf, size_t bytes);
    long write(const void *buf, size_t bytes);

    // 等放音环里的样本真的送到设备。播完一首歌必须走这一步再 close():close() 里
    // 的 DROP 会把还压在小半秒缓冲里的尾音直接扔掉,每首都断在结尾。
    // 内部是轮询 DELAY 而不是发 DRAIN —— 这块卡上 DRAIN 是空操作(见 .cpp)。
    bool drain();

private:
    // 关掉 xrun 重新武装。放音只 PREPARE(接着 write 会自己起流),录音要 PREPARE+START。
    bool restart();

    int fd_ = -1;
    bool playback_ = false;
    // 请求的环形缓冲时长。drain() 在驱动不认 DRAIN 时按它退化成等待。
    int buffer_ms_ = 0;
};

// 在 /proc/asound/cards 里找标识含 needle 的那张卡(比如 "UACCDC"),拼出它第 device
// 个 PCM 节点的路径。找不到返回空串。**别写死 card 0** —— HDMI 驱动先 probe 的话
// 卡号会换。
std::string alsa_find_pcm(const char *needle, int device, bool playback);

// TypixDeck 那块 UAC 声卡的 PCM 节点。找不到标识就退回 card 0:卡号确实会变,
// 但退回一个多半不对的路径,也好过整个功能直接不开。
std::string alsa_uac_pcm(int device, bool playback);

// 外接 USB 小尾巴(独立 USB DAC)的放音节点,没插时返回空串。判据是驱动的
// USB-Audio 标识而不是卡号/型号,所以换根尾巴也一样认。
std::string alsa_usb_dac_pcm(int device);

// 把 0..100 的播放音量写进 pcm_dev 所属声卡的硬件音量控件("PCM Playback
// Volume",双声道联动)。板载 UAC 的音量归启动器管,这条只给外接小尾巴用 ——
// 它自己的硬件音量没人调,系统音量键得直接写过去。
bool alsa_hw_volume_set(const std::string &pcm_dev, int percent);
