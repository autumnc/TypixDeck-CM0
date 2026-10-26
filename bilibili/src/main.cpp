// 哔哩哔哩的入口。LVGL 初始化 + 输入接线这段和 Launcher / flomo / weather 的 main.cpp
// 逐字一致(那套已经在真机上跑通过),只把界面层换成 ui.cpp。
//
// 唯一的差别是触屏:weather/GTD 每帧整片重建,得靠 ui.cpp 自己的命中表判点击,所以
// 要挂 touch_click_cb。这个 app 是常驻控件的(LVGL 事件回调直接挂在控件上),pointer
// indev 建出来让 LVGL 自己派发就够了。
#include "app.h"
#include "ui.h"

#include "api.h"
#include "backlight.h"
#include "font_manager.h"
#include "linux_console.h"
#include "linux_input.h"
#include "settings.h"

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

#ifndef BILI_DEFAULT_WIDTH
#define BILI_DEFAULT_WIDTH 1024
#endif
#ifndef BILI_DEFAULT_HEIGHT
#define BILI_DEFAULT_HEIGHT 768
#endif
#ifndef BILI_DEFAULT_INPUT
#define BILI_DEFAULT_INPUT "/dev/input/event0"
#endif
#ifndef BILI_DEFAULT_EXTRA_INPUTS
#define BILI_DEFAULT_EXTRA_INPUTS ""
#endif
#ifndef BILI_DEFAULT_TOUCH
#define BILI_DEFAULT_TOUCH ""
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

// --probe:不碰屏幕/输入,直接把热门、详情、playurl 的结果打到 stdout。设备上接口字段
// 一旦漂移,先跑这个看现场,比在界面上瞎猜快得多。
static int probe(const std::string &bvid_arg) {
    bili::Api api;
    bili::Json popular = api.popular(1);
    bili::Json list = popular.value("items", bili::Json::array());
    std::printf("popular: %zu 条 · more=%d\n", list.size(), (int)popular.value("more", false));
    if(!list.is_array() || list.empty()) {
        std::printf("popular 里没有视频,后面跳过\n");
        return 1;
    }
    // api.popular 已经把每条压成 summary 的形状了,这里直接看第一条。
    const bili::Json v = list[0];
    std::printf("items[0]: %s\n", v.dump().c_str());

    const std::string bvid = bvid_arg.empty() ? v.value("bvid", std::string()) : bvid_arg;
    if(bvid.empty()) return 1;

    const bili::Json d = api.detail(bvid);
    std::printf("detail: bvid=%s title=%s pages=%zu\n", d.value("bvid", "").c_str(),
                d.value("title", "").c_str(), d.value("pages", bili::Json::array()).size());
    const bili::Json pages = d.value("pages", bili::Json::array());
    if(pages.is_array() && !pages.empty()) {
        const int64_t cid = pages[0].value("cid", (int64_t)0);
        bili::Stream s = api.stream(bvid, cid);
        std::printf("stream: duration=%d quality=%d media_url_ok=%d\n", s.duration, s.quality,
                    (int)bili::media_url(s.url));
        std::printf("stream url: %s\n", s.url.substr(0, 160).c_str());
    }
    return 0;
}

int main(int argc, char **argv) {
    std::string probe_id;
    for(int i = 1; i < argc; i++) {
        if(std::strcmp(argv[i], "--probe") == 0) {
            if(i + 1 < argc && argv[i + 1][0] != '-') probe_id = argv[++i];
            return probe(probe_id);
        }
    }

    linux_console_enter_graphics();
    g_settings.begin();
    // 存过档位才去动硬件;没设过就保留系统开机时给的那个亮度
    int backlight = g_settings.backlight_percent();
    if(backlight > 0) backlight_set_percent(backlight);
    scan_fonts();

    lv_init();
    lv_tick_set_cb(tick_ms);

    const char *fb = default_framebuffer();
    prepare_framebuffer(fb);
    lv_display_t *disp = lv_linux_fbdev_create();
    lv_linux_fbdev_set_file(disp, fb);
    lv_display_set_resolution(disp, env_int("PJOURNAL_WIDTH", BILI_DEFAULT_WIDTH),
                              env_int("PJOURNAL_HEIGHT", BILI_DEFAULT_HEIGHT));
    // vc4drmfb 上 FBIOPUT_VSCREENINFO|FB_ACTIVATE_FORCE 会走一整次 atomic commit,
    // 而 fbdev 驱动每次刷屏都做一遍——屏幕看着就是在闪。这块 fb 本来就是要扫出去的
    // 同一块内存,mmap 写完立刻可见。
    if(getenv("PJOURNAL_FB_FORCE_REFRESH")) lv_linux_fbdev_set_force_refresh(disp, true);

    lv_freetype_init(512);

    ui_create();
    app_start();

    // 输入接线与 pjournal / Launcher / flomo / weather 的 main.cpp 逐字一致
    const char *input = getenv("PJOURNAL_INPUT");
    if(input && *input) {
        linux_input_start(input);
    } else {
        bool console = linux_input_start_console();
        if(console) linux_input_start_console_modifiers();
        else linux_input_start(BILI_DEFAULT_INPUT);
    }
    // 顶排四个 Consumer 码(114/115/225/224)只有这条 evdev 路到得了,不能省
    const char *extra_inputs = getenv("PJOURNAL_INPUTS");
    start_input_list(extra_inputs && *extra_inputs ? extra_inputs : BILI_DEFAULT_EXTRA_INPUTS);
    const char *touch = getenv("PJOURNAL_TOUCH");
    if(!touch) touch = BILI_DEFAULT_TOUCH;
    if(touch && *touch) lv_evdev_create(LV_INDEV_TYPE_POINTER, touch);

    while(!ui_should_quit()) {
        app_tick();       // 收后台任务、poll 播放器、推进定时的事
        ui_tick();        // 结构变了整片重建,否则只刷动态部分
        lv_timer_handler();
        usleep(5000);
    }
    // 正常退出来(△ / Ctrl+Q):VT 留在图形模式交给下一个进程(启动器),不切回文字
    // 控制台。启动器要的是无缝换屏,中间那一下白闪很扎眼。
    linux_console_set_handoff(true);
    linux_console_restore();
    return 0;
}
