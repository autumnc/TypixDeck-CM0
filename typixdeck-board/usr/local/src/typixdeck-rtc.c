/*
 * typixdeck-rtc —— 经 USB CDC 与 ESP32 固件交换 RX8130 的走时。
 *
 * 板子上这颗 RX8130 挂在 ESP32 自己的 I2C 上（7 位地址 0x32），Pi 的总线物理上
 * 够不着，唯一通路是 CDC 上的 RTC_GET / RTC_SET 命令（见 ESP32 固件 README）。
 *
 *   typixdeck-rtc restore   读 RTC → 设系统钟。开机时抢在 NTP 之前跑。
 *   typixdeck-rtc save      等系统钟可信 → 写回 RTC。NTP 校时后跑一次。
 *
 * 两种模式都只在 ESP32 跑着 app 时才有意义；失败一律非 0 退出，由调用方兜底
 * （pjournal 的 run 脚本会在 restore 失败时退回 fake-hwclock）。
 */
#define _DEFAULT_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define PORT "/dev/ttyACM0"
/* 应答是在 ESP32 的 cdc_stats_task 里攒的,那个循环 100ms 转一圈,实测往返 ~25ms。
 * 给 800ms 是 8 倍余量:这条路径挡在开机上屏前面,超时要fail 得快,别让
 * 「ESP32 没跑 app」这种情形白白拖慢开机(拿不到就退回 fake-hwclock,不亏)。 */
#define TIMEOUT_MS 800

/* 2026-01-01T00:00:00Z。早于它的一律当「没校过」：内核钟停在 1970，
 * fake-hwclock 的存档也可能很旧，只有明显晚于出厂日期才敢用。
 * 上界给得宽裕，主要用来挡「读到垃圾寄存器」（芯片只能表示 2000-2099）。 */
#define SANE_FLOOR 1767225600LL
#define SANE_CEIL  (SANE_FLOOR + 31536000LL * 50)

static int open_port(void)
{
    int fd = open(PORT, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) return -1;

    struct termios tio;
    if (tcgetattr(fd, &tio) == 0) {
        cfmakeraw(&tio);
        tio.c_cflag |= CLOCAL | CREAD;
        tio.c_cc[VMIN] = 0;
        tio.c_cc[VTIME] = 0;
        tcsetattr(fd, TCSANOW, &tio);
    }

    /* 关键一步：必须显式拉 DTR，ESP32 的 tud_cdc_connected() 才会成立、才会回话。
     * 光是「打开端口」不够 —— 实测 cdc_acm 在这种默认 termios 下不替我们拉 DTR，
     * 所以 shell 里 `echo ARM > /dev/ttyACM0` 那种写法读不到任何回复（0 字节）。
     * 刷机脚本能用 echo 发魔法串，是因为 reboot 那条路径不看 connected()。 */
    int bits = TIOCM_DTR | TIOCM_RTS;
    if (ioctl(fd, TIOCMBIS, &bits) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* 读一行（到 '\n' 为止，去掉尾部 \r），最多等 budget_ms。返回长度，<0 表示超时或出错。 */
static int read_line(int fd, char *out, size_t cap, int budget_ms)
{
    size_t n = 0;
    struct timespec t0, now;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    for (;;) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        long ms = (now.tv_sec - t0.tv_sec) * 1000 + (now.tv_nsec - t0.tv_nsec) / 1000000;
        if (ms >= budget_ms) return -1;

        char c;
        ssize_t r = read(fd, &c, 1);
        if (r == 1) {
            if (c == '\n') {
                while (n && out[n - 1] == '\r') n--;
                out[n] = '\0';
                return (int)n;
            }
            if (n + 1 < cap) out[n++] = c;
            continue;
        }
        if (r < 0 && errno != EAGAIN && errno != EINTR) return -1;
        usleep(2000);
    }
}

/* 能否被当作 "RTC_TIME <epoch> ... vlf=N stop=N" / "RTC_SET OK <epoch> ..."
 * 返回值：0 匹配；-1 不是这行；-2 是 ERR 应答。 */
static int parse_reply(const char *line, const char *want, long long *epoch, int *vlf, int *stop)
{
    if (!strncmp(line, "RTC_GET ERR", 11) || !strncmp(line, "RTC_SET ERR", 11)) return -2;

    size_t wl = strlen(want);
    if (strncmp(line, want, wl) || line[wl] != ' ') return -1;

    char *end = NULL;
    errno = 0;
    long long v = strtoll(line + wl + 1, &end, 10);
    if (end == line + wl + 1 || errno) return -1;
    *epoch = v;

    *vlf = -1;
    *stop = -1;
    const char *q = strstr(line, "vlf=");
    if (q) *vlf = atoi(q + 4);
    q = strstr(line, "stop=");
    if (q) *stop = atoi(q + 5);
    return 0;
}

/* 发一条命令并等对应的回答。返回 0 拿到应答，-1 超时/无应答，-2 芯片回 ERR。 */
static int talk(int fd, const char *cmd, const char *want, long long *epoch, int *vlf, int *stop)
{
    char buf[512];

    /* 排掉「连接问候 + 1Hz 统计行」的残留，免得把旧的统计行当成应答 */
    while (read_line(fd, buf, sizeof buf, 25) >= 0) { }

    if (write(fd, cmd, strlen(cmd)) != (ssize_t)strlen(cmd)) return -1;
    if (write(fd, "\n", 1) != 1) return -1;

    struct timespec t0, now;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        long ms = (now.tv_sec - t0.tv_sec) * 1000 + (now.tv_nsec - t0.tv_nsec) / 1000000;
        if (ms >= TIMEOUT_MS) return -1;
        int n = read_line(fd, buf, sizeof buf, (int)(TIMEOUT_MS - ms));
        if (n < 0) return -1;
        int r = parse_reply(buf, want, epoch, vlf, stop);
        if (r == -2) return -2;
        if (r == 0) return 0;
    }
}

static int do_restore(void)
{
    int fd = open_port();
    if (fd < 0) {
        fprintf(stderr, "rtc: 打不开 " PORT ": %s\n", strerror(errno));
        return 1;
    }
    usleep(50000);   /* 等 TinyUSB 那边看到 DTR */

    long long epoch = 0;
    int vlf = -1, stop = -1;
    int rc = talk(fd, "RTC_GET", "RTC_TIME", &epoch, &vlf, &stop);
    close(fd);

    if (rc == -2) { fprintf(stderr, "rtc: RTC_GET ERR（芯片寄存器像未初始化）\n"); return 1; }
    if (rc != 0)  { fprintf(stderr, "rtc: RTC_GET 无应答（ESP32 没跑 app？）\n"); return 1; }
    if (vlf != 0 || stop != 0) {
        fprintf(stderr, "rtc: 芯片报 vlf=%d stop=%d，时间不可信，不设\n", vlf, stop);
        return 1;
    }
    if (epoch < SANE_FLOOR || epoch > SANE_CEIL) {
        fprintf(stderr, "rtc: %lld 不在合理范围，不设\n", epoch);
        return 1;
    }

    struct timeval tv = { (time_t)epoch, 0 };
    if (settimeofday(&tv, NULL) != 0) {
        fprintf(stderr, "rtc: settimeofday: %s\n", strerror(errno));
        return 1;
    }
    printf("rtc: 系统钟 ← RTC %lld\n", epoch);
    return 0;
}

static int do_save(void)
{
    /* NTP 要等 wlan 起来才校时（实测约 1 分钟），这里慢慢等，最多半小时 */
    int i;
    for (i = 0; i < 360; i++) {
        time_t now = time(NULL);
        if (now >= SANE_FLOOR && now <= SANE_CEIL) break;
        sleep(5);
    }
    time_t now = time(NULL);
    if (i == 360) {
        fprintf(stderr, "rtc: 等不到可信的系统钟，放弃回写\n");
        return 1;
    }

    int fd = open_port();
    if (fd < 0) {
        fprintf(stderr, "rtc: 打不开 " PORT ": %s\n", strerror(errno));
        return 1;
    }
    usleep(50000);

    char cmd[64];
    snprintf(cmd, sizeof cmd, "RTC_SET %lld", (long long)now);

    long long epoch = 0;
    int vlf = -1, stop = -1;
    int rc = talk(fd, cmd, "RTC_SET OK", &epoch, &vlf, &stop);
    close(fd);

    if (rc == -2) { fprintf(stderr, "rtc: RTC_SET ERR\n"); return 1; }
    if (rc != 0)  { fprintf(stderr, "rtc: RTC_SET 无应答\n"); return 1; }
    printf("rtc: 芯片走时 ← 系统钟 %lld\n", (long long)now);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "用法: %s restore|save\n", argv[0]);
        return 2;
    }
    if (!strcmp(argv[1], "restore")) return do_restore();
    if (!strcmp(argv[1], "save")) return do_save();
    fprintf(stderr, "未知模式: %s\n", argv[1]);
    return 2;
}
