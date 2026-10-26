#include "app.h"
#include "backlight.h"
#include "file_util.h"
#include "input.h"
#include "linux_console.h"
#include "settings.h"
#include "ui.h"
#include "util.h"

#include <lvgl.h>
#include <src/drivers/display/fb/lv_linux_fbdev.h>
#include <src/drivers/evdev/lv_evdev.h>
#include <src/libs/freetype/lv_freetype.h>

#include "dict/dictionary.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <csignal>
#include <fcntl.h>
#include <linux/fb.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <string>
#include <unistd.h>

#ifndef DICT_DEFAULT_WIDTH
#define DICT_DEFAULT_WIDTH 1024
#endif
#ifndef DICT_DEFAULT_HEIGHT
#define DICT_DEFAULT_HEIGHT 768
#endif
#ifndef DICT_DEFAULT_INPUT
#define DICT_DEFAULT_INPUT "/dev/input/event0"
#endif
#ifndef DICT_DEFAULT_EXTRA_INPUTS
#define DICT_DEFAULT_EXTRA_INPUTS "/dev/input/event1"
#endif
#ifndef DICT_DEFAULT_TOUCH
#define DICT_DEFAULT_TOUCH ""
#endif

// 整个界面层只有一个入口:点击落在哪个控件上由 ui.cpp 自己维护的命中表判断。
// 逐个控件挂回调不行,界面每次重画都整片重建,回调得跟着重挂、对象删了还可能悬空。
static bool g_dragged = false;  // 这一次按下拖过东西,松手那下的 CLICKED 要丢掉

static void touch_click_cb(lv_event_t *e) {
    // 拖完松手,LVGL 照发 CLICKED —— 它那套「拖过就不算点按」的抑制只在被拖的
    // 控件自己能滚的时候才成立,而这里的控件都不滚。拖完顺手选中底下那一样东西
    // 显然不对,所以自己丢。
    if(g_dragged) return;
    lv_indev_t *indev = (lv_indev_t *)lv_event_get_target(e);
    if(!indev) return;
    lv_point_t p = {0, 0};
    lv_indev_get_point(indev, &p);
    app_tap((int)p.x, (int)p.y);
}

// 触摸拖动。LVGL 的 LV_EVENT_PRESSING 只发给「按下时命中的那个控件」,不发给
// indev,而界面里的控件每帧都重建、不挂回调 —— 事件这条路走不通,只能每圈自己读
// 指针位置算增量。读的时机在 lv_timer_handler() 之后:那时 indev 已经刷新过,
// 拿到的是这一步的最新位置。
static void poll_touch_drag(lv_indev_t *indev) {
    static bool down = false;
    static bool dragging = false;
    static lv_point_t origin = {0, 0};
    static lv_point_t last = {0, 0};
    if(!indev) return;

    if(lv_indev_get_state(indev) != LV_INDEV_STATE_PRESSED) {
        down = false;
        dragging = false;
        return;
    }

    lv_point_t p = {0, 0};
    lv_indev_get_point(indev, &p);
    if(!down) {
        down = true;
        dragging = false;
        origin = last = p;
        g_dragged = false;
        return;
    }
    // 手指刚搭上去会抖几个像素。还没离开按下点的这些都当点按 —— 不然每点一下,
    // 画面就顺着抖的那两像素往下漂一点。
    constexpr int kDragStartPx = 12;
    if(!dragging) {
        const int dx = (int)p.x - (int)origin.x;
        const int dy = (int)p.y - (int)origin.y;
        if(dx > -kDragStartPx && dx < kDragStartPx && dy > -kDragStartPx && dy < kDragStartPx) {
            last = p;
            return;
        }
        dragging = true;
        g_dragged = true;
    }
    const int dy = (int)p.y - (int)last.y;
    last = p;
    if(dy != 0) app_drag(dy);
}

static uint32_t tick_ms() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL);
}

static const char *default_framebuffer() {
    const char *fb = getenv("DICT_FB");
    if(fb && *fb) return fb;
    return "/dev/fb0";
}

static int env_int(const char *name, int fallback) {
    const char *v = getenv(name);
    if(!v || !*v) return fallback;
    char *end = nullptr;
    const long parsed = strtol(v, &end, 10);
    if(end == v || parsed <= 0 || parsed > 10000) return fallback;
    return (int)parsed;
}

// fbdev 驱动起来之前把屏幕抹黑。不抹的话上电时 framebuffer 里是上一次的残留,
// 第一帧画完之前会闪一下旧画面。
static void prepare_framebuffer(const char *path) {
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if(fd < 0) return;
    fb_var_screeninfo vinfo{};
    fb_fix_screeninfo finfo{};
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

// 被 kill 掉也要把 VT 从图形模式恢复回去,否则退出后那块控制台一直黑着。
static volatile sig_atomic_t g_signal_quit = 0;

static void on_signal(int) { g_signal_quit = 1; }

// 不开图形界面自检:只报告环境,用来把「显示起不来」和「逻辑不对」切开。
static int run_selftest() {
    g_settings.begin();
    printf("home: %s\n", home_dir().c_str());
    printf("theme: %s  ui_font_size: %d\n", g_settings.theme().c_str(), g_settings.ui_font_size());
    printf("dict dir: %s (%s)\n", g_settings.library_dir().c_str(),
           dir_exists(g_settings.library_dir()) ? "存在" : "不存在");
    printf("backlight: %s max=%d now=%d%%\n", backlight_device().c_str(), backlight_max(),
           backlight_current_percent());
    const char *fb = default_framebuffer();
    int fd = open(fb, O_RDWR | O_CLOEXEC);
    if(fd < 0) {
        printf("framebuffer %s: 打不开\n", fb);
    } else {
        fb_var_screeninfo vinfo{};
        if(ioctl(fd, FBIOGET_VSCREENINFO, &vinfo) == 0)
            printf("framebuffer %s: %ux%u %ubpp\n", fb, vinfo.xres, vinfo.yres,
                   vinfo.bits_per_pixel);
        close(fd);
    }
    return 0;
}

// 无界面地把扫到的词典打出来。适配层出问题时用它把「界面起不来」和「词典目录不对」
// 切开;设备上也能直接验一遍目录约定。
static int run_dict_list() {
    g_settings.begin();
    const std::string root = g_settings.library_dir();
    const std::vector<dict::Dictionary> all = dict::scan_dictionaries(root);
    printf("词典目录: %s\n", root.c_str());
    if(all.empty()) {
        printf("没找到词典(目录里要有一级子目录,且里面有 .mdx)\n");
        return 1;
    }
    for(const dict::Dictionary &d : all) {
        printf("%s\n", d.name.c_str());
        printf("  mdx: %s\n", d.mdx_path.c_str());
        if(!d.mdd_path.empty()) printf("  mdd: %s\n", d.mdd_path.c_str());
        if(!d.css_path.empty()) printf("  css: %s\n", d.css_path.c_str());
        printf("  合计: %s\n", format_size(d.total_bytes()).c_str());
    }
    return 0;
}

int main(int argc, char **argv) {
    for(int i = 1; i < argc; i++) {
        if(strcmp(argv[i], "--selftest") == 0) return run_selftest();
        if(strcmp(argv[i], "--list") == 0) return run_dict_list();
    }

    linux_console_set_tag("[词典] ");
    linux_console_enter_graphics();
    const int backlight = backlight_current_percent();
    if(backlight > 0) backlight_set_percent(backlight);

    lv_init();
    lv_tick_set_cb(tick_ms);

    const char *fb = default_framebuffer();
    prepare_framebuffer(fb);
    lv_display_t *disp = lv_linux_fbdev_create();
    lv_linux_fbdev_set_file(disp, fb);
    lv_display_set_resolution(disp, env_int("DICT_WIDTH", DICT_DEFAULT_WIDTH),
                              env_int("DICT_HEIGHT", DICT_DEFAULT_HEIGHT));
    if(getenv("DICT_FB_FORCE_REFRESH")) lv_linux_fbdev_set_force_refresh(disp, true);

    lv_freetype_init(512);
    app_create();

    const char *extra = getenv("DICT_INPUTS");
    input_start_list(extra && *extra ? extra : DICT_DEFAULT_EXTRA_INPUTS);
    const char *input = getenv("DICT_INPUT");
    input_start(input && *input ? input : DICT_DEFAULT_INPUT);

    const char *touch = getenv("DICT_TOUCH");
    if(!touch) touch = DICT_DEFAULT_TOUCH;
    lv_indev_t *touch_indev = nullptr;
    if(touch && *touch) touch_indev = lv_evdev_create(LV_INDEV_TYPE_POINTER, touch);
    // pointer indev 自己会发 CLICKED,挂在 indev 上就拿到了全屏的点击,不用管最后
    // 是哪个控件接住的。拖动不走事件,靠主循环轮询(见 poll_touch_drag)。
    if(touch_indev)
        lv_indev_add_event_cb(touch_indev, touch_click_cb, LV_EVENT_CLICKED, nullptr);

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    while(!app_should_quit() && !g_signal_quit) {
        app_tick();
        ui_tick();
        lv_timer_handler();
        poll_touch_drag(touch_indev);
        usleep(5000);
    }
    // 被信号撂倒时 app_request_quit() 那条路没走过,该存的还欠着一次落盘。
    if(!app_should_quit()) ui_shutdown();
    // 正常退出(△):VT 留在图形模式交给启动器,不切回文字控制台、不写退出提示 ——
    // 否则会先闪一帧控制台再被启动器覆盖。崩溃/信号那条路不走这里。
    linux_console_set_handoff(true);
    linux_console_restore();
    return 0;
}
