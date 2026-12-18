#include "app_ui.h"
#include "backlight.h"
#include "font_manager.h"
#include "journal_storage.h"
#include "linux_console.h"
#include "linux_ime.h"
#include "linux_input.h"
#include "settings.h"

#include <lvgl.h>
#include <src/drivers/display/fb/lv_linux_fbdev.h>
#include <src/drivers/evdev/lv_evdev.h>
#include <src/libs/freetype/lv_freetype.h>

#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <linux/fb.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>

#ifndef PJOURNAL_DEFAULT_WIDTH
#define PJOURNAL_DEFAULT_WIDTH 1024
#endif
#ifndef PJOURNAL_DEFAULT_HEIGHT
#define PJOURNAL_DEFAULT_HEIGHT 600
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

// 整个界面层只有一个入口:点击落在哪个控件上由 app_ui 自己判断——控件上挂了动作的直接跑,
// 正文那种没挂对象的按坐标算。逐个控件挂回调不行,界面每次重绘都整片重建,回调得跟着重挂、
// 对象删了还可能悬空。
static void touch_click_cb(lv_event_t * e) {
    lv_indev_t * indev = (lv_indev_t *)lv_event_get_target(e);
    if(!indev) return;
    // CLICKED 是 pointer indev 发的,target 是 indev 自己,param 才是被点中的控件。
    lv_obj_t * obj = (lv_obj_t *)lv_event_get_param(e);
    lv_point_t p = {0, 0};
    lv_indev_get_point(indev, &p);
    app_ui_tap((int)p.x, (int)p.y, obj);
}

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

    // 先扫当前用户的 ~/.fonts,没有再退到系统的。以前这里还有一条写死的 /root/.fonts,
    // 但 HOME=/root 时上面那次已经覆盖到了,换个用户跑那条又根本读不到。
    g_fonts.scan(home_dir() + "/.fonts");
    if(!g_fonts.fonts().empty()) return;
    g_fonts.scan("/usr/share/fonts");
}

int main() {
    linux_console_enter_graphics();
    g_settings.begin();
    // 存过档位才去动硬件;没设过就保留系统开机时给的那个亮度
    int backlight = g_settings.backlight_percent();
    if(backlight > 0) backlight_set_percent(backlight);
    g_journal.begin();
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
    // vc4drmfb 上 FBIOPUT_VSCREENINFO|FB_ACTIVATE_FORCE 会走一整次 atomic commit,
    // 实测 34ms(两个 vblank),而 fbdev 驱动每次刷屏都做一遍——屏幕看着就是在闪。
    // 这块 fb 是扫描输出的同一块内存,mmap 写完立刻可见,本来就不需要强制刷新。
    // 真遇到写进去不出画面的驱动,用环境变量把这个开关打开。
    if(getenv("PJOURNAL_FB_FORCE_REFRESH")) lv_linux_fbdev_set_force_refresh(disp, true);

    lv_freetype_init(512);
    app_ui_create();

    const char *input = getenv("PJOURNAL_INPUT");
    if(input && *input) {
        linux_input_start(input);
    } else {
        bool console = linux_input_start_console();
        if(console) linux_input_start_console_modifiers();
        else linux_input_start(PJOURNAL_DEFAULT_INPUT);
    }
    const char *extra_inputs = getenv("PJOURNAL_INPUTS");
    start_input_list(extra_inputs && *extra_inputs ? extra_inputs : PJOURNAL_DEFAULT_EXTRA_INPUTS);
    const char *touch = getenv("PJOURNAL_TOUCH");
    if(!touch) touch = PJOURNAL_DEFAULT_TOUCH;
    lv_indev_t *touch_indev = NULL;
    if(touch && *touch) touch_indev = lv_evdev_create(LV_INDEV_TYPE_POINTER, touch);
    // pointer indev 自己会发 PRESSED/CLICKED 这些事件,挂在 indev 上就拿到了全屏的点击,
    // 不用管最后是哪个控件接住的。
    if(touch_indev) lv_indev_add_event_cb(touch_indev, touch_click_cb, LV_EVENT_CLICKED, NULL);

    while(!app_ui_should_quit()) {
        app_ui_tick();
        // 睡到下一个 LVGL timer 或界面建议的轮询间隔为止;按键会写 eventfd 把
        // 这里立刻叫醒,所以不必再用固定 5ms 空转。
        const uint32_t next = lv_timer_handler();
        g_linux_ime.flush_user_dict_idle();
        int wait_ms = app_ui_poll_interval_ms();
        if(next != LV_NO_TIMER_READY && next < (uint32_t)wait_ms) wait_ms = (int)next;
        if(wait_ms < 1) wait_ms = 1;
        linux_input_wait(wait_ms);
    }
    g_linux_ime.flush_user_dict_now();
    if(app_ui_reload_requested()) {
        // 原地换一份新进程:输入法、字体、主题这些只在启动时读的设置都能干净生效。
        // 必须 exec 真实路径而不是 /proc/self/exe,否则内核会把 comm 改成 "exe",
        // 部署脚本的 pkill -x pjournal-lvgl 就找不到进程了。
        linux_console_restore();
        char exe[4096] = {};
        ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
        if(n > 0) {
            exe[n] = 0;
            execl(exe, "pjournal-lvgl", (char *)nullptr);
        }
        _exit(1);
    }
    // 主循环正常退出来(「回到启动器」/ Ctrl+Q):VT 留在图形模式交给下一个进程,
    // 不切回文字控制台。启动器要的是无缝换屏,中间那一下白闪很扎眼。
    linux_console_set_handoff(true);
    linux_console_restore();
    return 0;
}
