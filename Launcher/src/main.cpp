#include "apps.h"
#include "launcher_ui.h"

#include "backlight.h"
#include "font_manager.h"
#include "linux_console.h"
#include "linux_input.h"
#include "settings.h"
#include "wifi_manager.h"

#include <lvgl.h>
#include <src/drivers/display/fb/lv_linux_fbdev.h>
#include <src/drivers/evdev/lv_evdev.h>
#include <src/libs/freetype/lv_freetype.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <csignal>
#include <linux/fb.h>
#include <linux/input.h>
#include <poll.h>
#include <sstream>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

#ifndef PJOURNAL_DEFAULT_WIDTH
#define PJOURNAL_DEFAULT_WIDTH 1024
#endif
#ifndef PJOURNAL_DEFAULT_HEIGHT
#define PJOURNAL_DEFAULT_HEIGHT 768
#endif
#ifndef PJOURNAL_DEFAULT_INPUT
#define PJOURNAL_DEFAULT_INPUT "/dev/input/event0"
#endif
#ifndef PJOURNAL_DEFAULT_EXTRA_INPUTS
#define PJOURNAL_DEFAULT_EXTRA_INPUTS "/dev/input/event1"
#endif
#ifndef PJOURNAL_DEFAULT_TOUCH
#define PJOURNAL_DEFAULT_TOUCH ""
#endif

static uint32_t tick_ms() {
    timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL);
}

static const char *default_framebuffer() {
    const char *fb = getenv("PJOURNAL_FB");
    if(fb && *fb) return fb;
    return "/dev/fb0";
}

static int env_int(const char *name, int fallback) {
    const char *v = getenv(name);
    if(!v || !*v) return fallback;
    char *end = nullptr;
    long parsed = strtol(v, &end, 10);
    if(end == v || parsed <= 0 || parsed > 10000) return fallback;
    return (int)parsed;
}

static void prepare_framebuffer(const char *path) {
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if(fd < 0) return;
    fb_var_screeninfo vinfo {};
    fb_fix_screeninfo finfo {};
    if(ioctl(fd, FBIOGET_VSCREENINFO, &vinfo) == 0) {
        vinfo.xoffset = 0;
        vinfo.yoffset = 0;
        vinfo.activate = FB_ACTIVATE_NOW;
        ioctl(fd, FBIOPUT_VSCREENINFO, &vinfo);
    }
    if(ioctl(fd, FBIOGET_FSCREENINFO, &finfo) == 0 && finfo.smem_len > 0) {
        void *mem = mmap(nullptr, finfo.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if(mem != MAP_FAILED) {
            memset(mem, 0, finfo.smem_len);
            msync(mem, finfo.smem_len, MS_SYNC);
            munmap(mem, finfo.smem_len);
        }
    }
    close(fd);
}

static void start_input_list(const char *list) {
    if(!list || !*list) return;
    std::stringstream ss(list);
    std::string device;
    while(std::getline(ss, device, ',')) {
        size_t first = device.find_first_not_of(" \t");
        size_t last = device.find_last_not_of(" \t");
        if(first == std::string::npos) continue;
        linux_input_start(device.substr(first, last - first + 1));
    }
}

static void scan_fonts() {
    const char *font_dir = getenv("PJOURNAL_FONT_DIR");
    if(font_dir && *font_dir) {
        g_fonts.scan(font_dir);
        return;
    }
    g_fonts.scan(home_dir() + "/.fonts");
    if(!g_fonts.fonts().empty()) return;
    g_fonts.scan("/usr/share/fonts");
}

// exec 走人。这里不 fork —— 进程原地变成目标 app,VT7 的会话/ctty/HOME 全继承过去。
// 唯一的要求是 exec 前那一刻别再分配内存/加锁:路径和 argv 都在这里提前备好。
// 返回就说明 exec 失败了(权限、格式不对),把 errno 交回去由主循环写在状态栏上。
static int exec_app(const std::string &path, const std::string &name) {
    std::vector<char> path_buf(path.begin(), path.end());
    path_buf.push_back('\0');
    std::vector<char> name_buf(name.begin(), name.end());
    name_buf.push_back('\0');
    char *argv[] = {name_buf.data(), nullptr};

    // 记下上次进的是哪个 app,下次开机把光标放上去。写的时候会 fsync
    // (见 launcher_state_write),必须在 exec 之前真落到盘上。
    launcher_state_write("last_app", name);

    // 不调 linux_console_restore():exec 不跑 atexit,VT 留在 KD_GRAPHICS 上正好,
    // 目标 app 自己会再设一遍,否则屏幕会闪一下文字控制台。
    execv(path_buf.data(), argv);
    return errno;
}

// 界面主体。跑在监督进程 fork 出来的那个子进程里 —— 用户在网格上选中 app 时,这一份
// 进程就 execv 过去变成那个 app(见 exec_app),所以它退出时不会回到这里,而是回到
// 监督进程的 waitpid。
static int run_ui() {
    linux_console_enter_graphics();
    g_settings.begin();
    // 存过档位才去动硬件;没设过就保留系统开机时给的那个亮度
    int backlight = g_settings.backlight_percent();
    if(backlight > 0) backlight_set_percent(backlight);
    // 用户上次关了 WiFi 电源:开机服务会重新上电,这里按设置再关一次
    if(g_wifi.power_control_available() && !g_settings.wifi_power()) {
        std::string ignored;
        g_wifi.set_power(false, ignored);
    }
    scan_fonts();

    lv_init();
    lv_tick_set_cb(tick_ms);

    const char *fb = default_framebuffer();
    prepare_framebuffer(fb);
    lv_display_t *disp = lv_linux_fbdev_create();
    lv_linux_fbdev_set_file(disp, fb);
    lv_display_set_resolution(disp,
                              env_int("PJOURNAL_WIDTH", PJOURNAL_DEFAULT_WIDTH),
                              env_int("PJOURNAL_HEIGHT", PJOURNAL_DEFAULT_HEIGHT));
    // vc4drmfb 上 FBIOPUT_VSCREENINFO|FB_ACTIVATE_FORCE 会走一整次 atomic commit(实测
    // 34ms),而 fbdev 驱动每次刷屏都做一遍——屏幕看着就是在闪。这块 fb 本来就是要扫
    // 出去的同一块内存,mmap 写完立刻可见。真遇到写进去不出画面的驱动再打开这个开关。
    if(getenv("PJOURNAL_FB_FORCE_REFRESH")) lv_linux_fbdev_set_force_refresh(disp, true);

    lv_freetype_init(512);

    // 光标停在上次用的那个 app 上 —— 只是选中,不自动启动:开机停在网格上等用户自己选。
    launcher_ui_create(launcher_state_read("last_app"));

    // 输入接线与 pjournal 的 main.cpp 逐字一致 —— 这套已经在真机上跑通过。
    const char *input = getenv("PJOURNAL_INPUT");
    if(input && *input) {
        linux_input_start(input);
    } else {
        bool console = linux_input_start_console();
        if(console) linux_input_start_console_modifiers();
        else linux_input_start(PJOURNAL_DEFAULT_INPUT);
    }
    // 顶排四个 Consumer 码(114/115/225/224)只有这条 evdev 路到得了,不能省
    const char *extra_inputs = getenv("PJOURNAL_INPUTS");
    start_input_list(extra_inputs && *extra_inputs ? extra_inputs : PJOURNAL_DEFAULT_EXTRA_INPUTS);
    const char *touch = getenv("PJOURNAL_TOUCH");
    if(!touch) touch = PJOURNAL_DEFAULT_TOUCH;
    if(touch && *touch) lv_evdev_create(LV_INDEV_TYPE_POINTER, touch);

    while(!launcher_ui_should_quit()) {
        launcher_ui_tick();
        lv_timer_handler();
        usleep(5000);

        // 取请求 → 写状态 → exec。exec 成功就再也回不到这儿了。
        std::string target = launcher_ui_take_launch_request();
        if(target.empty()) continue;
        size_t slash = target.rfind('/');
        std::string name = slash == std::string::npos ? target : target.substr(slash + 1);
        int err = exec_app(target, name);
        // exec 失败(权限、格式不对,正常扫出来的可执行文件不该走到这儿):错误写在
        // 状态栏上,界面不崩,用户还能选别的。
        launcher_ui_set_error("启动 " + name + " 失败: " + strerror(err));
    }
    linux_console_restore();
    return 0;
}

// ===========================================================================
// 全局自动关屏(监督进程里掐表)
// ===========================================================================
// 界面不是常驻的:选中 app 就 exec 过去,退出再 fork 一个回来。真正从头活到尾的只有
// 监督进程,而且所有界面都从它 fork 出去 —— 所以「多久没人动就灭背光、任何输入亮
// 回来」放在这里做一次,启动器和所有 app 一起生效,各 app 一行都不用改。
//
// 灭屏期间用 EVIOCGRAB 把键盘/顶排/触摸全抓住。不抓的话,唤醒那一下会同时送进 app:
// 黑屏时按 ✕ 会直接把 app 退掉、触摸会点中看不见的按钮。内核 grab 连 /dev/tty 那条
// 控制台输入一起挡(events 只发给 grab 的那个 handle),所以控制台模式和 evdev 模式
// 都盖得住。唤醒时先亮屏再松开 grab;松手那一下可能只到 release,各 app 对「没按过
// 的松手」都是无动作。
//
// 计时读取的是共享设置 ~/.pjournal-lvgl/settings/screen_off_minutes(设置页在
// launcher_ui.cpp 的「自动关屏」;0 = 永不关屏)。每秒重读,改完不用重启。
namespace {

struct IdleDevice {
    int fd = -1;
    bool grabbed = false;
};

static bool idle_append_path(std::vector<std::string> &out, const std::string &path) {
    if(path.empty()) return false;
    for(const std::string &p : out)
        if(p == path) return false;
    out.push_back(path);
    return true;
}

static void idle_append_list(std::vector<std::string> &out, const char *list) {
    if(!list || !*list) return;
    std::stringstream ss(list);
    std::string item;
    while(std::getline(ss, item, ',')) {
        size_t first = item.find_first_not_of(" \t");
        size_t last = item.find_last_not_of(" \t");
        if(first == std::string::npos) continue;
        idle_append_path(out, item.substr(first, last - first + 1));
    }
}

// 和 run_ui() 打开输入的那套同源。控制台模式下键盘字符走 /dev/tty,但那些字符也是
// 这块键盘(event0)喂进去的:抓 event0 连 tty 一起停,所以默认那支无论如何都要算上。
static std::vector<std::string> idle_device_paths() {
    std::vector<std::string> out;
    const char *input = getenv("PJOURNAL_INPUT");
    idle_append_path(out, input && *input ? std::string(input) : std::string(PJOURNAL_DEFAULT_INPUT));
    const char *extra = getenv("PJOURNAL_INPUTS");
    idle_append_list(out, extra && *extra ? extra : PJOURNAL_DEFAULT_EXTRA_INPUTS);
    const char *touch = getenv("PJOURNAL_TOUCH");
    if(!touch) touch = PJOURNAL_DEFAULT_TOUCH;
    idle_append_path(out, touch && *touch ? std::string(touch) : std::string());
    return out;
}

// 直接读文件,不走 Settings:那份按进程缓存,监督进程要每秒看到最新值。
static int idle_read_minutes() {
    const std::string path = home_dir() + "/.pjournal-lvgl/settings/screen_off_minutes";
    FILE *f = fopen(path.c_str(), "rb");
    if(!f) return 0;
    int n = 0;
    if(fscanf(f, "%d", &n) != 1) n = 0;
    fclose(f);
    if(n < 0) n = 0;
    if(n > 24 * 60) n = 24 * 60;
    return n;
}

static std::string backlight_raw_path() {
    const std::string dir = backlight_device();
    return dir.empty() ? std::string() : dir + "/brightness";
}

static int backlight_read_raw() {
    const std::string path = backlight_raw_path();
    if(path.empty()) return -1;
    FILE *f = fopen(path.c_str(), "rb");
    if(!f) return -1;
    int raw = -1;
    if(fscanf(f, "%d", &raw) != 1) raw = -1;
    fclose(f);
    return raw;
}

static bool backlight_write_raw(int raw) {
    const std::string path = backlight_raw_path();
    if(path.empty() || raw < 0) return false;
    FILE *f = fopen(path.c_str(), "w");
    if(!f) return false;
    const bool ok = fprintf(f, "%d", raw) > 0;
    return fclose(f) == 0 && ok;
}

class IdleMonitor {
public:
    ~IdleMonitor() { stop(); }

    void start() {
        for(const std::string &path : idle_device_paths()) {
            int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if(fd >= 0) devs_.push_back({fd, false});
        }
        thread_ = std::thread([this] { loop(); });
    }

    void stop() {
        stop_.store(true);
        if(thread_.joinable()) thread_.join();
        for(IdleDevice &d : devs_) {
            release_grab(d);
            close(d.fd);
            d.fd = -1;
        }
        devs_.clear();
    }

private:
    static bool take_grab(IdleDevice &d) {
        if(d.grabbed) return true;
        d.grabbed = ioctl(d.fd, EVIOCGRAB, (void *)1) == 0;
        return d.grabbed;
    }

    static void release_grab(IdleDevice &d) {
        if(!d.grabbed) return;
        ioctl(d.fd, EVIOCGRAB, (void *)0);
        d.grabbed = false;
    }

    bool grab_all() {
        for(IdleDevice &d : devs_)
            if(!take_grab(d)) {
                ungrab_all();
                return false;
            }
        return !devs_.empty();
    }

    void ungrab_all() {
        for(IdleDevice &d : devs_) release_grab(d);
    }

    // 返回这一轮有没有人动过;pointer_down 顺带记着触摸是不是还按着。
    bool read_activity(bool &pointer_down) {
        bool activity = false;
        std::vector<pollfd> pfds;
        pfds.reserve(devs_.size());
        for(IdleDevice &d : devs_) pfds.push_back({d.fd, POLLIN, 0});
        const int pr = poll(pfds.data(), pfds.size(), 100);
        if(pr <= 0) return false;

        for(size_t i = 0; i < devs_.size(); ++i) {
            if(!(pfds[i].revents & (POLLIN | POLLERR | POLLHUP))) continue;
            input_event evs[64];
            for(;;) {
                const ssize_t n = read(devs_[i].fd, evs, sizeof(evs));
                if(n <= 0) break;
                for(ssize_t off = 0; off + (ssize_t)sizeof(input_event) <= n;
                    off += (ssize_t)sizeof(input_event)) {
                    const input_event &ev = *reinterpret_cast<const input_event *>(
                        reinterpret_cast<const char *>(evs) + off);
                    // EV_MSC/SYN/LED 这类是伴随事件,别拿它们续命;键盘按住时的自动
                    // 重复(value 2)要算,不然一直按着方向键也会熄屏。
                    if(ev.type == EV_KEY) {
                        if(ev.value == 0 && ev.code != BTN_TOUCH) continue;
                        if(ev.code == BTN_TOUCH) pointer_down = ev.value != 0;
                        activity = true;
                    } else if(ev.type == EV_ABS || ev.type == EV_REL) {
                        activity = true;
                    }
                }
            }
        }
        return activity;
    }

    void loop() {
        uint32_t last_activity = tick_ms();
        uint32_t next_check = 0;
        int minutes = 0;
        bool blanked = false;
        bool pointer_down = false;
        int saved_raw = 0;

        while(!stop_.load()) {
            const uint32_t now = tick_ms();
            if((int32_t)(now - next_check) >= 0) {
                next_check = now + 1000;
                minutes = idle_read_minutes();
            }

            const bool activity = read_activity(pointer_down);

            if(blanked) {
                if(activity || minutes == 0) {
                    // 先亮再松:亮屏这一步不能让 app 看见,否则那一下会被当成真按键。
                    backlight_write_raw(saved_raw);
                    ungrab_all();
                    blanked = false;
                    last_activity = tick_ms();
                }
                continue;
            }

            if(activity || pointer_down) last_activity = tick_ms();
            if(minutes <= 0 || pointer_down) continue;
            if((int32_t)(tick_ms() - last_activity) < minutes * 60000) continue;

            const int raw = backlight_read_raw();
            // <= 0:已经有别人灭了(电源菜单里的「关屏」、Ctrl+△)。别抢:那套有自己的
            // 唤醒口,这里再灭一次只会让唤醒状态对不上。
            if(raw <= 0) continue;
            if(!grab_all()) continue;
            if(!backlight_write_raw(0)) {
                ungrab_all();
                continue;
            }
            saved_raw = raw;
            blanked = true;
        }

        // 监督进程要退出(或者 app 已退出要 fork 下一个):黑着屏交出去太吓人。
        // 已经灭着(不是自己灭的)就别多手,原样留着。
        if(blanked) backlight_write_raw(saved_raw);
        ungrab_all();
    }

    std::vector<IdleDevice> devs_;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

}  // namespace

// ===========================================================================
// 常驻监督进程
// ===========================================================================
// 它是 openvt 那趟 exec 的目标,开机起一次就一直活着:fork 出界面子进程、回收它、
// 再 fork 下一个。界面子进程选中 app 后就地 execv 过去,那个 pid 一路继承下来 ——
// 所以 app 就是这里的**直接子进程**,退出即被 waitpid 收走。好处是「从 app 回到启动器」
// 只是 fork 一下(几十毫秒),不必再让 runsv 把整条 run 脚本(typixdeck-rtc、登录 shell、
// openvt)重跑一遍;上一版那个「app 退出 → openvt -w 卡在僵尸上 → 启动器再也回不来」
// 的死法也就没了。
//
// 除了自动关屏那个监听线程(见上面一节),自己**不碰**任何东西:不开 fb0、不初始化
// LVGL、不读 /dev/tty。界面和输入统统在子进程里,同一时刻系统里还是只有那一份在跑 ——
// /dev/tty 有两个读者时字节会被劈开,所以监督进程只读 evdev(每个 evdev 客户端有自己的
// 队列,和 tty 那条路互不影响);真正要独占输入的只有灭屏期间那一小段 EVIOCGRAB。
static int run_supervisor() {
    // runsv 停服务时发的是 TERM,而 openvt -w 只等子进程、不往下转信号:没有这一句,
    // openvt 一死这里就变成没人管的孤儿,还占着 VT7。(PDEATHSIG 只是订阅,真到父进程
    // 先走的那一瞬才发信号,所以设完再核一次父进程还在不在。)
    prctl(PR_SET_PDEATHSIG, SIGTERM);
    if(getppid() == 1) return 0;

    // 监督进程自己不产出任何输出,但子进程 fork 时会继承这两个 fd —— 先接到 /dev/null,
    // 免得启动早期(子进程还没进图形模式)的报错写到 VT7 上闪一下。
    int nullfd = open("/dev/null", O_RDWR | O_CLOEXEC);
    if(nullfd >= 0) {
        dup2(nullfd, STDOUT_FILENO);
        dup2(nullfd, STDERR_FILENO);
        if(nullfd > STDERR_FILENO) close(nullfd);
    }

    for(;;) {
        pid_t pid = fork();
        if(pid < 0) {   // 内存紧张时 fork 会失败,喘口气再试,别打成忙等
            usleep(200000);
            continue;
        }
        if(pid == 0) {
            // 子进程也挂到监督进程身上:监督进程没了(或被 kill),界面/app 跟着退,
            // 不然会留下一份没人收、还占着 fb0 的进程。
            prctl(PR_SET_PDEATHSIG, SIGTERM);
            if(getppid() == 1) _exit(0);
            return run_ui();
        }

        // 放在 fork 之后起、下一次 fork 之前停:fork 的时候进程里只有主线程,
        // 不会带着一个正在跑(可能正握着锁)的线程去复制地址空间。
        IdleMonitor idle;
        idle.start();
        const uint32_t started = tick_ms();
        int status = 0;
        while(waitpid(pid, &status, 0) < 0) {
            if(errno == EINTR) continue;
            break;   // ECHILD 之类:这一轮没什么可收的,重新 fork
        }
        idle.stop();
        // 刚起来就退出(崩溃、exec 失败)说明是坏的,隔半秒再重开,别把 400MB 的板子
        // 打成一秒几百次的 fork 风暴。正常「从 app 回启动器」不会走到这儿(app 至少
        // 活过一会儿)。
        if((uint32_t)(tick_ms() - started) < 1500) usleep(500000);
    }
}

int main() { return run_supervisor(); }
