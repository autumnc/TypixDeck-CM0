#include "linux_audio.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

// ── 内核 ABI ────────────────────────────────────────────────────────────────
// 设备上没装 alsa-lib,这几个结构和 ioctl 号得自己抄一份。布局必须和内核
// include/uapi/sound/asound.h 完全一致 —— _IOWR 的号里带 sizeof(struct),差一个
// 字节 ioctl 就会返回 ENOTTY。
namespace {

struct snd_mask { unsigned int bits[8]; };

struct snd_interval {
    unsigned int min, max;
    unsigned int openmin : 1, openmax : 1, integer : 1, empty : 1;
};

struct snd_pcm_hw_params {
    unsigned int flags;
    struct snd_mask masks[3];
    struct snd_mask mres[5];
    struct snd_interval intervals[12];
    struct snd_interval ires[9];
    unsigned int rmask, cmask, info, msbits, rate_num, rate_den;
    unsigned long fifo_size;
    unsigned char reserved[64];
};

// masks[] 按 ACCESS/FORMAT/SUBFORMAT 的枚举值当下标;intervals[] 从 SAMPLE_BITS 起,
// 而 SAMPLE_BITS 的枚举值是 3,所以它的下标一律是「枚举值 - 3」。把枚举值当数组下标用
// 会一路越界读到后面的 ires[] 上,refine 出来的东西看着像结果其实全是错的。
constexpr int P_ACCESS = 0, P_FORMAT = 1, P_SUBFORMAT = 2;
constexpr int I_SAMPLE_BITS = 0, I_CHANNELS = 2, I_RATE = 3;
constexpr int I_PERIOD_TIME = 4, I_BUFFER_TIME = 8;

constexpr int FMT_S16_LE = 2;
constexpr int ACCESS_RW_INTERLEAVED = 3;

#define IOCTL_HW_REFINE _IOWR('A', 0x10, struct snd_pcm_hw_params)
#define IOCTL_HW_PARAMS _IOWR('A', 0x11, struct snd_pcm_hw_params)
#define IOCTL_PREPARE   _IO('A', 0x40)
#define IOCTL_START     _IO('A', 0x42)
#define IOCTL_DROP      _IO('A', 0x43)
#define IOCTL_DRAIN     _IO('A', 0x44)
// 参数是「还剩多少帧没送给设备」。signed long —— 64 位核上 ioctl 号里的长度字段
// 必须是 8(kernel 的 snd_pcm_sframes_t 就是 signed long),写成 int 会 ENOTTY。
#define IOCTL_DELAY     _IOR('A', 0x21, long)

void mask_any(struct snd_mask *m) { memset(m->bits, 0xff, sizeof(m->bits)); }
void mask_only(struct snd_mask *m, int bit) {
    memset(m->bits, 0, sizeof(m->bits));
    m->bits[bit / 32] |= 1u << (bit % 32);
}
void iv_any(struct snd_interval *i) {
    i->min = 0;
    i->max = ~0u;
    i->openmin = i->openmax = i->integer = i->empty = 0;
}
void iv_fix(struct snd_interval *i, unsigned int v) {
    i->min = i->max = v;
    i->openmin = i->openmax = i->empty = 0;
    i->integer = 1;
}

// 抄 alsa-lib 的做法:hw_refine 要反复调到 rmask==0(没有参数再被改动了)为止。
// rmask 每次进来都种 ~0,意思是「所有参数都是变的,把所有规则过一遍」——不种的话
// refine 只会去算被标了 changed 的那几个参数,拿回来的还是原样。
int refine(int fd, struct snd_pcm_hw_params *p) {
    p->rmask = ~0u;
    for (int i = 0; i < 64; i++) {
        if (ioctl(fd, IOCTL_HW_REFINE, p) < 0) return -errno;
        if (!p->rmask) return 0;
    }
    return -ELOOP;
}

// 钉死访问方式/格式/声道/采样率/位深。buffer_ms > 0 时再钉住 period/buffer 时间,
// 给放音压延迟;驱动不接受就先退回不约束再试一遍。
bool configure(int fd, int rate, int channels, int buffer_ms) {
    for (int pass = 0; pass < 2; pass++) {
        const bool constrain = pass == 0 && buffer_ms > 0;

        struct snd_pcm_hw_params p;
        memset(&p, 0, sizeof p);
        for (int i = 0; i < 3; i++) mask_any(&p.masks[i]);
        for (int i = 0; i < 12; i++) iv_any(&p.intervals[i]);
        if (refine(fd, &p)) return false;

        mask_only(&p.masks[P_ACCESS], ACCESS_RW_INTERLEAVED);
        mask_only(&p.masks[P_FORMAT], FMT_S16_LE);
        mask_only(&p.masks[P_SUBFORMAT], 0);
        iv_fix(&p.intervals[I_RATE], (unsigned int)rate);
        iv_fix(&p.intervals[I_CHANNELS], (unsigned int)channels);
        iv_fix(&p.intervals[I_SAMPLE_BITS], 16);
        if (constrain) {
            iv_fix(&p.intervals[I_PERIOD_TIME], 10000);                  // 10ms
            iv_fix(&p.intervals[I_BUFFER_TIME], (unsigned int)buffer_ms * 1000);
        }

        if (refine(fd, &p)) {
            if (constrain) continue;
            return false;
        }
        if (ioctl(fd, IOCTL_HW_PARAMS, &p) == 0) return true;
        if (!constrain) return false;
    }
    return false;
}

}  // namespace

AlsaPcm::~AlsaPcm() { close(); }

bool AlsaPcm::open(const char *dev, bool playback, int rate, int channels, int buffer_ms) {
    close();
    int fd = ::open(dev, O_RDWR | O_CLOEXEC);
    if (fd < 0) return false;
    if (!configure(fd, rate, channels, playback ? buffer_ms : 0)) {
        ::close(fd);
        return false;
    }
    fd_ = fd;
    playback_ = playback;
    buffer_ms_ = playback ? buffer_ms : 0;
    if (!restart()) {
        close();
        return false;
    }
    return true;
}

// 重新武装:放音只要 PREPARE —— 后面接着 write,内核会自己把流带起来(实测这块
// UAC 声卡的放音 START 一律返回 EPIPE,不是真错);录音那条路必须真 START,否则
// read 一个字节都拿不到。
bool AlsaPcm::restart() {
    if (fd_ < 0) return false;
    if (ioctl(fd_, IOCTL_PREPARE) < 0) return false;
    return playback_ ? true : ioctl(fd_, IOCTL_START) == 0;
}

void AlsaPcm::close() {
    if (fd_ < 0) return;
    ioctl(fd_, IOCTL_DROP);
    ::close(fd_);
    fd_ = -1;
    buffer_ms_ = 0;
}

bool AlsaPcm::drain() {
    if (fd_ < 0 || !playback_) return false;
    // 别指望 DRAIN:这块 UAC 声卡上那个 ioctl 立刻返回 0、什么都不等(实测每首歌
    // 都短 0.24s —— close() 的 DROP 把还压在环里的尾音连同 USB 在途的那一段一起
    // 扔了)。改成自己盯 DELAY:它就是「还剩多少帧没送到设备」,盯着它掉到 0 再关,
    // 附带那段在途延迟也一起等掉。
    const timespec pause = {0, 20 * 1000 * 1000};
    for (int i = 0; i < 500; i++) {  // 最多 10s,正常情况十几轮就结束了
        long delay = 0;
        const int ret = ioctl(fd_, IOCTL_DELAY, &delay);
        // 缓冲见底后驱动把流置成 XRUN,DELAY 就改回 EPIPE。在 drain 这个语境里这
        // 不是错:XRUN 说明环里的最后一帧也已经交给设备了(小尾巴上是这个行为,
        // 板载 UAC 则会先看到 delay<=0)。
        if (ret < 0) {
            if (errno == EPIPE || errno == ESTRPIPE) return true;
            break;
        }
        if (delay <= 0) return true;
        nanosleep(&pause, nullptr);
    }
    // DELAY 都不认的话最后兜一下底,总比立刻 DROP 强。
    if (buffer_ms_ > 0) usleep((useconds_t)buffer_ms_ * 1000);
    return false;
}

long AlsaPcm::read(void *buf, size_t bytes) {
    if (fd_ < 0) return -EBADF;
    // 过载(EPIPE)时内核把流停了:重新 PREPARE+START 接着读,不要把它当错误往上报,
    // 否则一次 xrun 就把整段录音断掉。
    for (int retry = 0; retry < 4; retry++) {
        ssize_t n = ::read(fd_, buf, bytes);
        if (n >= 0) return (long)n;
        if (errno == EINTR) continue;
        if (errno == EPIPE || errno == ESTRPIPE || errno == EBADFD) {
            if (restart()) continue;
        }
        return -errno;
    }
    return 0;
}

long AlsaPcm::write(const void *buf, size_t bytes) {
    if (fd_ < 0) return -EBADF;
    const char *p = (const char *)buf;
    size_t done = 0;
    for (int retry = 0; retry < 4 && done < bytes;) {
        ssize_t n = ::write(fd_, p + done, bytes - done);
        if (n > 0) {
            done += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EPIPE || errno == ESTRPIPE || errno == EBADFD)) {
            if (restart()) { retry++; continue; }
        }
        if (n < 0) return -errno;
        break;
    }
    return (long)done;
}

std::string alsa_find_pcm(const char *needle, int device, bool playback) {
    // /proc/asound/cards 的行长这样:
    //   " 0 [UACCDC         ]: USB-Audio - TypixDeck UAC+CDC"
    FILE *f = fopen("/proc/asound/cards", "re");
    if (!f) return std::string();
    char line[256];
    int found = -1;
    while (fgets(line, sizeof line, f)) {
        const char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p < '0' || *p > '9') continue;
        const int idx = atoi(p);
        while (*p && *p != '[') p++;
        if (!*p) continue;
        if (strstr(p, needle)) {
            found = idx;
            break;
        }
    }
    fclose(f);
    if (found < 0) return std::string();

    char path[64];
    snprintf(path, sizeof path, "/dev/snd/pcmC%dD%d%c", found, device, playback ? 'p' : 'c');
    return std::string(path);
}

std::string alsa_uac_pcm(int device, bool playback) {
    std::string path = alsa_find_pcm("UACCDC", device, playback);
    if(!path.empty()) return path;
    char fallback[64];
    snprintf(fallback, sizeof fallback, "/dev/snd/pcmC0D%d%c", device, playback ? 'p' : 'c');
    return std::string(fallback);
}

std::string alsa_usb_dac_pcm(int device) {
    // 卡号会变,型号也会换,所以只认「驱动是 USB-Audio、id 不是板载 UACCDC」。
    // 板载那块 ESP32 UAC 同样报 USB-Audio,靠 id 排掉;vc4-hdmi 的驱动名不是
    // USB-Audio,自然也不会被选中。
    FILE *f = fopen("/proc/asound/cards", "re");
    if(!f) return std::string();
    char line[256];
    int found = -1;
    while(fgets(line, sizeof line, f)) {
        const char *p = line;
        while(*p == ' ' || *p == '\t') p++;
        if(*p < '0' || *p > '9') continue;  // 续行(设备位置那行)不是卡片行
        const int idx = atoi(p);
        while(*p && *p != '[') p++;
        if(!*p) continue;
        const char *id_end = strchr(p, ']');
        if(!id_end) continue;
        if(id_end - p > 6 && strncmp(p + 1, "UACCDC", 6) == 0) continue;
        const char *driver = id_end + 1;
        while(*driver == ' ' || *driver == '\t' || *driver == ':') driver++;
        if(strncmp(driver, "USB-Audio", 9) != 0) continue;
        found = idx;
        break;
    }
    fclose(f);
    if(found < 0) return std::string();

    char path[64];
    snprintf(path, sizeof path, "/dev/snd/pcmC%dD%d%c", found, device, 'p');
    return std::string(path);
}
