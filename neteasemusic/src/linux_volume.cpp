#include "linux_audio.h"

// 设备上没装 alsa-lib,但 linux-api-headers 那份内核 UAPI 头是在的
// (/usr/include/sound/asound.h),control 的结构和 ioctl 号直接用它 —— PCM 那几个
// 结构在 linux_audio.cpp 里是手抄的,那份历史更早,这里没必要再抄一遍。
#include <sound/asound.h>

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cmath>
#include <string>

namespace {

// "/dev/snd/pcmC2D0p" → "/dev/snd/controlC2"。控件和 PCM 同卡不同节点,卡号只
// 能从路径里刨。
std::string control_dev_for(const std::string &pcm_dev) {
    const size_t pos = pcm_dev.find("pcmC");
    if(pos == std::string::npos) return std::string();
    const int card = atoi(pcm_dev.c_str() + pos + 4);
    if(card < 0) return std::string();
    return "/dev/snd/controlC" + std::to_string(card);
}

}  // namespace

bool alsa_hw_volume_set(const std::string &pcm_dev, int percent) {
    if(percent < 0) percent = 0;
    if(percent > 100) percent = 100;

    const std::string dev = control_dev_for(pcm_dev);
    if(dev.empty()) return false;
    const int fd = open(dev.c_str(), O_RDWR | O_CLOEXEC);
    if(fd < 0) return false;

    // 只填 iface/name/index、numid 留 0:内核按 (iface, device, subdevice, name,
    // index) 找。index=0 是双声道联动那一个。
    struct snd_ctl_elem_id id;
    memset(&id, 0, sizeof id);
    id.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
    snprintf((char *)id.name, sizeof id.name, "%s", "PCM Playback Volume");

    struct snd_ctl_elem_info info;
    memset(&info, 0, sizeof info);
    info.id = id;
    if(ioctl(fd, SNDRV_CTL_IOCTL_ELEM_INFO, &info) < 0 ||
       info.type != SNDRV_CTL_ELEM_TYPE_INTEGER || info.count < 1) {
        close(fd);
        return false;
    }

    // 沿用播放器的平方音量曲线:线性增益 (p/100)^2 换成 dB 就是 40*log10(p/100)。
    // 小尾巴这个控件的最低档是 -60 dB(实测 CS43198 的 dB 范围是 -60..0),按 dB
    // 折算到控件原始值 —— 同一个百分比在板载和小尾巴上听起来差不多,插上不会
    // 突然掉一大截。换成别的尾巴,只要它也是满档 0 dB,曲线照样成立。
    const double db = percent > 0 ? 40.0 * std::log10((double)percent / 100.0) : -60.0;
    double frac = 1.0 + db / 60.0;
    if(frac < 0.0) frac = 0.0;
    if(frac > 1.0) frac = 1.0;
    const long lo = (long)info.value.integer.min;
    const long hi = (long)info.value.integer.max;
    const long value = lo + (long)((double)(hi - lo) * frac + 0.5);

    struct snd_ctl_elem_value val;
    memset(&val, 0, sizeof val);
    val.id = id;
    for(unsigned i = 0; i < info.count && i < 128; ++i) val.value.integer.value[i] = value;
    const bool ok = ioctl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &val) >= 0;
    close(fd);
    return ok;
}
