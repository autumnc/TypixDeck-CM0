/*
 * typixdeck-pi-info —— 把 Linux 侧的状态经 USB CDC 报给 ESP32 的仪表盘。
 *
 * 原厂 Pi 系统里这是 systemd 的 typixdeck-pi-info.service;这台跑 Void + runit,
 * 那份服务没跟过来,ESP32 上就一直是「typixdeck-pi-info 服务未运行」。这里重写一份。
 *
 * 协议(见 ESP32 固件 main/ui.h)：每 2s 一行
 *     EGGFLY_PI_INFO model=CM0 rev=1.0 cpu=62.8 fan=0 fanpwm=40 ...
 * ESP32 认行里 "PI_INFO " 之后的内容,按 key 取空格分隔的值;超过 8s 没收到就当离线。
 * 整行必须压在 ~150 字节以内 —— 对面 tud_cdc_rx_cb 的行缓冲只有 160。
 *
 * 端口那套和 typixdeck-rtc.c 一样:DTR 必须显式拉,光 open 不够。
 * 但这里**只写不读**:端口要和 typixdeck-rtc 共用,谁读了谁就把 RTC 的应答吃掉。
 *
 * 不发某项就等于「没有这个传感器」,仪表盘那格显示「无」。NVMe 这类本机不存在的
 * 直接不发,别编一个假值。
 */
#define _DEFAULT_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define PORT "/dev/ttyACM0"
#define INTERVAL_MS 2000
#define LINE_MAX 220
#define RETRY_MS 2000

/* ------------------------------------------------------------------ 小工具 */

/* 读文件全部内容并掐掉尾部换行。成功返回 1。 */
static int slurp(const char *path, char *out, size_t n)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    ssize_t r = read(fd, out, n - 1);
    close(fd);
    if (r <= 0) return 0;
    out[r] = '\0';
    while (r > 0 && (out[r - 1] == '\n' || out[r - 1] == '\r')) out[--r] = '\0';
    return 1;
}

/* 追加 " key=值"，位置不够就整段丢掉(不截半行)。返回新的长度。 */
static size_t app(char *buf, size_t cap, size_t off, const char *fmt, ...)
{
    if (off >= cap - 1) return off;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + off, cap - off, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= cap - off) return off;   /* 挤不下就别放 */
    return off + (size_t)n;
}

/* 按 /sys/class/hwmon 的 name 找目录，want 为 NULL 表示随便哪个都行；
 * attr 非 NULL 时还要求该属性存在。找到返回 1 并把目录路径写进 out。 */
static int hwmon_find(const char *want, const char *attr, char *out, size_t n)
{
    DIR *d = opendir("/sys/class/hwmon");
    if (!d) return 0;
    struct dirent *e;
    int found = 0;
    while (!found && (e = readdir(d))) {
        if (strncmp(e->d_name, "hwmon", 5)) continue;
        char dir[128], path[192], name[64];
        snprintf(dir, sizeof dir, "/sys/class/hwmon/%.100s", e->d_name);
        snprintf(path, sizeof path, "%s/name", dir);
        if (!slurp(path, name, sizeof name)) continue;
        if (want && strcmp(name, want)) continue;
        if (attr) {
            snprintf(path, sizeof path, "%s/%s", dir, attr);
            if (access(path, R_OK)) continue;
        }
        snprintf(out, n, "%s", dir);
        found = 1;
    }
    closedir(d);
    return found;
}

/* --------------------------------------------------------------- 各项取值 */

/* CPU 温度(°C)。hmon 的 cpu_thermal 和 thermal_zone0 是同一颗,先 hwmon 后 thermal。 */
static int cpu_temp(double *out)
{
    char dir[128], path[192], v[32];
    if (hwmon_find("cpu_thermal", "temp1_input", dir, sizeof dir)) {
        snprintf(path, sizeof path, "%s/temp1_input", dir);
        if (slurp(path, v, sizeof v)) { *out = atof(v) / 1000.0; return 1; }
    }
    /* 退路:逐个 thermal_zone 找 type == cpu-thermal */
    DIR *d = opendir("/sys/class/thermal");
    if (!d) return 0;
    struct dirent *e;
    int found = 0;
    while (!found && (e = readdir(d))) {
        if (strncmp(e->d_name, "thermal_zone", 12)) continue;
        char type[64];
        snprintf(path, sizeof path, "/sys/class/thermal/%.100s/type", e->d_name);
        if (!slurp(path, type, sizeof type) || strcmp(type, "cpu-thermal")) continue;
        snprintf(path, sizeof path, "/sys/class/thermal/%.100s/temp", e->d_name);
        if (slurp(path, v, sizeof v)) { *out = atof(v) / 1000.0; found = 1; }
    }
    closedir(d);
    return found;
}

/* NVMe 温度(°C)。没有 NVMe 的板子(hwmon 里没那个 name)就返回 0，不发这一项。 */
static int nvme_temp(int *out)
{
    char dir[128], path[192], v[32];
    if (!hwmon_find("nvme", "temp1_input", dir, sizeof dir)) return 0;
    snprintf(path, sizeof path, "%s/temp1_input", dir);
    if (!slurp(path, v, sizeof v)) return 0;
    *out = atoi(v) / 1000;
    return 1;
}

/* 风扇:转速 + 占空比 + 来源。CM4/CM5 上是 emc2301/pwmfan 两种控制器共存,
 * 谁有转速读数就报谁(和原厂脚本一个口径)。都没接就返回 0。 */
static int fan_info(int *rpm, int *pwm, char *src, size_t sn)
{
    static const char *prefer[] = { "emc2301", "emc2305", "pwmfan" };
    char dir[128] = "";
    for (unsigned i = 0; i < sizeof prefer / sizeof prefer[0] && !dir[0]; i++)
        hwmon_find(prefer[i], "fan1_input", dir, sizeof dir);
    if (!dir[0] && !hwmon_find(NULL, "fan1_input", dir, sizeof dir)) return 0;

    char path[192], v[32];
    snprintf(path, sizeof path, "%s/fan1_input", dir);
    if (!slurp(path, v, sizeof v)) return 0;
    *rpm = atoi(v);
    *pwm = -1;
    snprintf(path, sizeof path, "%s/pwm1", dir);
    if (slurp(path, v, sizeof v)) *pwm = atoi(v) * 100 / 255;
    snprintf(path, sizeof path, "%s/name", dir);
    if (!slurp(path, src, sn)) src[0] = '\0';
    return 1;
}

/* 降频/低压标志位。/dev/vcio 的 property ioctl 必须写成 _IOWR(100,0,char*)
 * (写成 int 会被内核判成另一个 cmd 直接 EINVAL,实测过)。 */
struct vc_msg {
    uint32_t size, code, tag, buf_size, data_size, value, end;
};

static int throttled(uint32_t *out)
{
    int fd = open("/dev/vcio", O_RDWR);
    if (fd < 0) return 0;
    struct vc_msg m;
    memset(&m, 0, sizeof m);
    m.size = sizeof m;
    m.tag = 0x00030046;             /* GET_THROTTLED */
    m.buf_size = 4;
    m.data_size = 4;
    int r = ioctl(fd, _IOWR(100, 0, char *), &m);
    close(fd);
    if (r < 0) return 0;
    if (m.code != 0x80000000) return 0;   /* 0x80000000 = RESPONSE_SUCCESS */
    *out = m.value;
    return 1;
}

/* 当前主频(MHz)。 */
static int cpu_mhz(int *out)
{
    char v[32];
    if (!slurp("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", v, sizeof v)) return 0;
    *out = atoi(v) / 1000;
    return 1;
}

/* 型号简称 + 版本。device-tree 里是 "Raspberry Pi Compute Module 0 Rev 1.0",
 * 仪表盘那格只有十几个字宽,所以压成 "CM0" / "1.0"。 */
static void model_rev(char *model, size_t mn, char *rev, size_t rn)
{
    char s[128] = "";
    slurp("/proc/device-tree/model", s, sizeof s);
    snprintf(model, mn, "PI");
    rev[0] = '\0';
    const char *cm = strstr(s, "Compute Module ");
    if (cm) {
        cm += strlen("Compute Module ");
        char num[8];
        size_t i = 0;
        while (cm[i] >= '0' && cm[i] <= '9' && i < sizeof num - 1) { num[i] = cm[i]; i++; }
        num[i] = '\0';
        if (i) snprintf(model, mn, "CM%s", num);
    }
    const char *r = strstr(s, " Rev ");
    if (r) snprintf(rev, rn, "%s", r + strlen(" Rev "));
}

/* ----------------------------------------------------------------- 端口 */

static int open_port(void)
{
    int fd = open(PORT, O_WRONLY | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) return -1;

    struct termios tio;
    if (tcgetattr(fd, &tio) == 0) {
        cfmakeraw(&tio);
        tio.c_cflag |= CLOCAL | CREAD;
        tio.c_cc[VMIN] = 0;
        tio.c_cc[VTIME] = 0;
        tcsetattr(fd, TCSANOW, &tio);
    }

    /* 同 typixdeck-rtc.c:不显式拉 DTR,ESP32 那边 tud_cdc_connected() 不成立。
     * 这里只是发数据不至于收不到,但和原厂行为保持一致,省得踩别的坑。 */
    int bits = TIOCM_DTR | TIOCM_RTS;
    if (ioctl(fd, TIOCMBIS, &bits) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* ------------------------------------------------------------ 组装一行 */

static size_t build_line(char *buf, size_t cap)
{
    size_t off = 0;
    char model[24], rev[16], src[32], v[48];
    double t;
    int n, m;
    uint32_t bits;

    off = app(buf, cap, off, "EGGFLY_PI_INFO");
    model_rev(model, sizeof model, rev, sizeof rev);
    off = app(buf, cap, off, " model=%s", model);
    if (rev[0]) off = app(buf, cap, off, " rev=%s", rev);
    if (cpu_temp(&t)) off = app(buf, cap, off, " cpu=%.1f", t);
    if (nvme_temp(&n)) off = app(buf, cap, off, " nvme=%d", n);
    if (fan_info(&n, &m, src, sizeof src)) {
        off = app(buf, cap, off, " fan=%d", n);
        if (m >= 0) off = app(buf, cap, off, " fanpwm=%d", m);
        if (src[0]) off = app(buf, cap, off, " fansrc=%s", src);
    }
    if (throttled(&bits)) off = app(buf, cap, off, " thr=0x%x", bits);
    if (cpu_mhz(&n)) off = app(buf, cap, off, " freq=%d", n);
    if (slurp("/proc/loadavg", v, sizeof v)) {
        char *sp = strchr(v, ' ');
        if (sp) *sp = '\0';
        off = app(buf, cap, off, " load=%s", v);
    }
    if (slurp("/proc/uptime", v, sizeof v)) {
        char *sp = strchr(v, ' ');
        if (sp) *sp = '\0';
        off = app(buf, cap, off, " up=%ld", atol(v));
    }
    if (off < cap - 1) buf[off++] = '\n';
    buf[off] = '\0';
    return off;
}

int main(int argc, char **argv)
{
    char line[LINE_MAX];
    int fd = -1;

    /* 不连 ESP32 也能看一眼到底会发出什么(排查时用) */
    if (argc == 2 && !strcmp(argv[1], "--print")) {
        build_line(line, sizeof line);
        fputs(line, stdout);
        return 0;
    }

    for (;;) {
        if (fd < 0) {
            fd = open_port();
            if (fd < 0) {
                fprintf(stderr, "pi-info: 打不开 " PORT ": %s\n", strerror(errno));
                struct timespec ts = { RETRY_MS / 1000, (RETRY_MS % 1000) * 1000000L };
                nanosleep(&ts, NULL);
                continue;
            }
            usleep(50000);      /* 等 TinyUSB 那边看到 DTR */
        }

        size_t n = build_line(line, sizeof line);
        if (write(fd, line, n) != (ssize_t)n) {
            /* ESP32 重启 / 重新枚举都会走到这。关掉重开,下一轮再试。 */
            fprintf(stderr, "pi-info: 写 " PORT " 失败: %s\n", strerror(errno));
            close(fd);
            fd = -1;
            sleep(1);
            continue;
        }

        struct timespec ts = { INTERVAL_MS / 1000, (INTERVAL_MS % 1000) * 1000000L };
        nanosleep(&ts, NULL);
    }
}
