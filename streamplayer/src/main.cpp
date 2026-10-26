// 入口:LVGL/fb0 初始化、输入接线、主循环、启动器交接。界面本身全在 app.cpp 里。
//
// 这一份的骨架(进入图形模式、背光、刷屏前 mmap 清一遍、evdev 接线、退出时交还 VT)
// 与 GTD/pjournal 的 main.cpp 逐字同源 —— 那套已经在真机上跑通过。
#include "app.h"

#include "backlight.h"
#include "linux_console.h"
#include "linux_input.h"
#include "settings.h"
#include "ui_browse.h"
#include "voice_hold.h"

#include <lvgl.h>
#include <src/drivers/display/fb/lv_linux_fbdev.h>
#include <src/drivers/evdev/lv_evdev.h>
#include <src/libs/freetype/lv_freetype.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <linux/fb.h>
#include <sstream>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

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

// 整个界面层只有一个点击入口:点中哪个控件由 app 自己按坐标判断。逐个控件挂回调不行 ——
// 界面每次重绘都整片重建,回调得跟着重挂、对象删了还可能悬空。
static void touch_click_cb(lv_event_t *e) {
    lv_indev_t *indev = (lv_indev_t *)lv_event_get_target(e);
    if(!indev) return;
    // CLICKED 是 pointer indev 发的,target 是 indev 自己,param 才是被点中的控件。
    lv_obj_t *obj = (lv_obj_t *)lv_event_get_param(e);
    lv_point_t p = {0, 0};
    lv_indev_get_point(indev, &p);
    app_tap((int)p.x, (int)p.y, obj);
}

int main() {
    linux_console_enter_graphics();
    g_settings.begin();
    // 存过档位才去动硬件;没设过就保留系统开机时给的那个亮度。
    int backlight = g_settings.backlight_percent();
    if(backlight > 0) backlight_set_percent(backlight);

    lv_init();
    lv_tick_set_cb(tick_ms);

    const char *fb = default_framebuffer();
    prepare_framebuffer(fb);
    lv_display_t *disp = lv_linux_fbdev_create();
    lv_linux_fbdev_set_file(disp, fb);
    lv_display_set_resolution(disp, env_int("PJOURNAL_WIDTH", PJOURNAL_DEFAULT_WIDTH),
                              env_int("PJOURNAL_HEIGHT", PJOURNAL_DEFAULT_HEIGHT));
    // vc4drmfb 上 FBIOPUT_VSCREENINFO|FB_ACTIVATE_FORCE 会走一整次 atomic commit(实测
    // 34ms),而 fbdev 驱动每次刷屏都做一遍 —— 屏幕看着就是在闪。这块 fb 本来就是要扫
    // 出去的同一块内存,mmap 写完立刻可见。真遇到写进去不出画面的驱动再打开这个开关。
    if(getenv("PJOURNAL_FB_FORCE_REFRESH")) lv_linux_fbdev_set_force_refresh(disp, true);

    lv_freetype_init(512);
    app_create();

    // 输入接线与 pjournal/GTD 的 main.cpp 逐字一致。
    const char *input = getenv("PJOURNAL_INPUT");
    if(input && *input) {
        linux_input_start(input);
    } else {
        bool console = linux_input_start_console();
        if(console) linux_input_start_console_modifiers();
        else linux_input_start(PJOURNAL_DEFAULT_INPUT);
    }
    // 顶排四个 Consumer 码(114/115/225/224)只有这条 evdev 路到得了,不能省。
    const char *extra_inputs = getenv("PJOURNAL_INPUTS");
    start_input_list(extra_inputs && *extra_inputs ? extra_inputs : PJOURNAL_DEFAULT_EXTRA_INPUTS);
    const char *touch = getenv("PJOURNAL_TOUCH");
    if(!touch) touch = PJOURNAL_DEFAULT_TOUCH;
    if(touch && *touch) {
        lv_indev_t *touch_indev = lv_evdev_create(LV_INDEV_TYPE_POINTER, touch);
        if(touch_indev) lv_indev_add_event_cb(touch_indev, touch_click_cb, LV_EVENT_CLICKED, NULL);
    }

    while(!app_should_quit()) {
        app_tick();
        lv_timer_handler();
        usleep(5000);
    }
    // 退出前把 VT 交还给下一个进程(启动器)。它要的是无缝换屏,中间那一下白闪很扎眼。
    linux_console_set_handoff(true);
    linux_console_restore();
    return 0;
}

// ===========================================================================
// linux_input.cpp 要的 5 个符号(它只声明,不依赖任何界面实现)
// ===========================================================================

extern "C" void app_ui_handle_key(int key) {
    app_handle_key(key);
}

extern "C" void app_ui_request_quit() {
    app_request_quit();
}

// 只认「最外层」:Ctrl+Q 只有在浏览页(没有子界面)的时候才退得出去。播放视图算子界面。
extern "C" bool app_ui_is_main_screen() {
    return app_is_main_screen();
}

extern "C" bool app_ui_voice_hold_begin() {
    // 本 app 没接输入法,只在「有输入框聚焦」时才把长按空格交给听写;其余情况不响应。
    if(!ui_browse::voice_ready()) return false;
    return voice_hold_begin();
}

extern "C" void app_ui_voice_hold_end() {
    voice_hold_end();
}
