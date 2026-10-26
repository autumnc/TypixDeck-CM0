#include "linux_volume.h"

// 设备上没装 alsa-lib,但 linux-api-headers 那份 UAPI 头是在的(/usr/include/sound/asound.h),
// 结构和 SNDRV_CTL_IOCTL_* 的号直接用它就行 —— 和 linux_audio.cpp 手抄一份的原因不同:
// 那边要的 snd_pcm_hw_params 在这份头里也有,只是当时没注意。
#include <sound/asound.h>

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <string>

#include "settings.h"

namespace {

constexpr const char *kElemName = "PCM Playback Volume";
// index=0 是双声道那一个(cmask=0x3,一次写两边);index=1 是单声道版本,不用。
constexpr unsigned int kElemIndex = 0;
// 实测范围:ALSA 侧 0..50,ESP 内部 0..100,2 倍关系。
constexpr int kPercentPerUnit = 2;
constexpr int kStepPercent = 10;

// 卡号会变(HDMI 驱动先 probe 的话 UAC 就不是 0 了),照 /proc/asound/cards 里带
// UACCDC 那一行的序号拼 /dev/snd/controlC<n>。找不到退回 0 —— 和 linux_audio.cpp 找
// PCM 节点一个道理:退一个多半不对的路径,也好过整个功能直接不开。
std::string control_dev() {
    int idx = -1;
    if (FILE *f = fopen("/proc/asound/cards", "re")) {
        char line[256];
        while (fgets(line, sizeof line, f)) {
            const char *p = line;
            while (*p == ' ' || *p == '\t') p++;
            if (*p < '0' || *p > '9') continue;
            const int n = atoi(p);
            while (*p && *p != '[') p++;
            if (*p && strstr(p, "UACCDC")) { idx = n; break; }
        }
        fclose(f);
    }
    if (idx < 0) idx = 0;
    return "/dev/snd/controlC" + std::to_string(idx);
}

// 只填 iface/name/index、numid 留 0:内核的 snd_ctl_find_id 在 numid 为 0 时按
// (iface, device, subdevice, name, index) 找,所以不必先 ELEM_LIST 枚举一遍。
// 名字里的 index 是"同名控件的第几个",别和 id.index 的语义搞混。
void fill_id(snd_ctl_elem_id &id) {
    memset(&id, 0, sizeof id);
    id.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
    id.index = kElemIndex;
    snprintf((char *)id.name, sizeof id.name, "%s", kElemName);
}

// 打开控件并把当前值读出来(ALSA 单位,-1 表示没读到)。
int read_units() {
    const std::string dev = control_dev();
    const int fd = open(dev.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) return -1;

    snd_ctl_elem_id id;
    fill_id(id);

    snd_ctl_elem_info info;
    memset(&info, 0, sizeof info);
    info.id = id;
    if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_INFO, &info) < 0 || info.count < 1) {
        close(fd);
        return -1;
    }

    snd_ctl_elem_value val;
    memset(&val, 0, sizeof val);
    val.id = id;
    const int ret = ioctl(fd, SNDRV_CTL_IOCTL_ELEM_READ, &val);
    close(fd);
    if (ret < 0) return -1;
    return (int)val.value.integer.value[0];
}

// 写 ALSA 单位,两个声道一起写(这个控件是 cmask=0x3 的联动控件)。
bool write_units(int units) {
    const std::string dev = control_dev();
    const int fd = open(dev.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) return false;

    snd_ctl_elem_id id;
    fill_id(id);

    snd_ctl_elem_info info;
    memset(&info, 0, sizeof info);
    info.id = id;
    if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_INFO, &info) < 0 || info.count < 1) {
        close(fd);
        return false;
    }
    if (units < (int)info.value.integer.min) units = (int)info.value.integer.min;
    if (units > (int)info.value.integer.max) units = (int)info.value.integer.max;

    snd_ctl_elem_value val;
    memset(&val, 0, sizeof val);
    val.id = id;
    for (unsigned int i = 0; i < info.count && i < 128; ++i) val.value.integer.value[i] = units;
    const int ret = ioctl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &val);
    close(fd);
    return ret >= 0;
}

}  // namespace

int volume_percent_get() {
    const int units = read_units();
    return units < 0 ? -1 : units * kPercentPerUnit;
}

int volume_percent_set(int percent) {
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    return write_units(percent / kPercentPerUnit) ? 0 : -1;
}

int volume_step(int dir) {
    const int units = read_units();
    if (units < 0) return -1;
    int next = units + (dir > 0 ? 1 : -1) * (kStepPercent / kPercentPerUnit);
    if (!write_units(next)) return -1;
    // 写下去的值才是准的:write_units 会把超范围的夹回硬件能接受的那一档。
    const int now = read_units();
    if (now < 0) return -1;
    const int percent = now * kPercentPerUnit;
    // 边调边落盘,关机再开还是这一档。这块接口没有 EV_REP(按住不会自动重复),
    // 一次按键就一次写,不存在背光那边「重复事件把闪存写爆」的顾虑。
    g_settings.set("volume", std::to_string(percent));
    return percent;
}

void volume_apply_saved() {
    // 和背光一样存共用设置目录(一键一文件)。没存过就用 60 —— ESP32 固件开机
    // 自己也是 60,对齐它,免得第一次调音量从 UAC 报的假满格往下跳。
    const int percent = atoi(g_settings.get("volume", "60").c_str());
    volume_percent_set(percent);
}
