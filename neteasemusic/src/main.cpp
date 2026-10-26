#include "app.h"
#include "api.h"
#include "backlight.h"
#include "download.h"
#include "font_manager.h"
#include "input.h"
#include "linux_console.h"
#include "player.h"
#include "util.h"

#include <lvgl.h>
#include <src/drivers/display/fb/lv_linux_fbdev.h>
#include <src/drivers/evdev/lv_evdev.h>
#include <src/libs/freetype/lv_freetype.h>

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

#ifndef NETEASE_DEFAULT_WIDTH
#define NETEASE_DEFAULT_WIDTH 1024
#endif
#ifndef NETEASE_DEFAULT_HEIGHT
#define NETEASE_DEFAULT_HEIGHT 768
#endif
#ifndef NETEASE_DEFAULT_INPUT
#define NETEASE_DEFAULT_INPUT "/dev/input/event0"
#endif
#ifndef NETEASE_DEFAULT_EXTRA_INPUTS
#define NETEASE_DEFAULT_EXTRA_INPUTS "/dev/input/event1"
#endif
#ifndef NETEASE_DEFAULT_TOUCH
#define NETEASE_DEFAULT_TOUCH ""
#endif

// 整个界面层只有一个入口:点击落在哪个控件上由 ui.cpp 自己判断。逐个控件挂回调不行,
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

// 上下划走 LVGL 的手势识别:位移超过 gesture_limit 就发 GESTURE,这个事件它也发给
// indev 自己(和 CLICKED 一样),所以在 indev 上挂一个回调就能收全屏的划动。
static void touch_gesture_cb(lv_event_t *e) {
    lv_indev_t *indev = (lv_indev_t *)lv_event_get_target(e);
    if(!indev) return;
    const lv_dir_t dir = lv_indev_get_gesture_dir(indev);
    if(dir == LV_DIR_TOP || dir == LV_DIR_BOTTOM) app_swipe(dir);
}

static uint32_t tick_ms() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL);
}

static const char *default_framebuffer() {
    const char *fb = getenv("NETEASE_FB");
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

static void scan_fonts() {
    const char *font_dir = getenv("NETEASE_FONT_DIR");
    if(font_dir && *font_dir) {
        g_fonts.scan(font_dir);
        return;
    }
    // 先扫当前用户的 ~/.fonts,没有再退到系统的。
    g_fonts.scan(home_dir() + "/.fonts");
    if(!g_fonts.fonts().empty()) return;
    g_fonts.scan("/usr/share/fonts");
}

// 被 kill 掉也要把 VT 从图形模式恢复回去,否则退出后那块控制台一直黑着。
static volatile sig_atomic_t g_signal_quit = 0;

static void on_signal(int) { g_signal_quit = 1; }

// 网络自检:不碰 LVGL / framebuffer / ALSA,只跑一次 weapi 请求打到 stdout。
// 用来把「加密写错」和「界面没画出来」这两类问题切开 —— 屏幕上什么都不显示时,
// 先跑这个看是接口不通还是渲染不通。
static int run_selftest() {
    CloudApi api;
    const char *cookie_file = getenv("NETEASE_COOKIE_FILE");
    if(cookie_file && *cookie_file) {
        FILE *f = fopen(cookie_file, "rb");
        if(f) {
            std::string cookie;
            char buf[4096];
            size_t n = 0;
            while((n = fread(buf, 1, sizeof(buf), f)) > 0) cookie.append(buf, n);
            fclose(f);
            while(!cookie.empty() && (cookie.back() == '\n' || cookie.back() == '\r')) cookie.pop_back();
            api.set_cookie(cookie);
            printf("cookie: %zu 字节\n", cookie.size());
        }
    }

    std::vector<Song> songs;
    std::string err;
    if(!api.search("周杰伦", 5, songs, err)) {
        printf("搜索失败: %s\n", err.c_str());
        return 1;
    }
    printf("搜索到 %zu 首\n", songs.size());
    if(songs.empty()) return 1;

    const Song &first = songs.front();
    printf("ID: %lld\n", (long long)first.id);
    printf("Name: %s\n", first.name.c_str());
    printf("Artists: %s\n", first.artists.c_str());
    printf("Album: %s\n", first.album.c_str());
    printf("Duration: %d ms\n", first.duration_ms);
    printf("Cover: %s\n", first.cover_url.c_str());
    printf("Cookie: %s\n", api.cookie().c_str());

    // 下面这几步只报告,不算失败 —— 没登录时 song_url 本来就可能被拒,那不是 bug。
    std::vector<LyricLine> lines;
    if(api.lyrics(first.id, lines, err))
        printf("歌词 %zu 行\n", lines.size());
    else
        printf("歌词失败: %s\n", err.c_str());
    for(size_t i = 0; i < lines.size() && i < 3; i++)
        printf("  %6d ms  %s\n", lines[i].time_ms, lines[i].text.c_str());
    if(!lines.empty())
        printf("  进度 0 ms 落在第 %d 行\n", active_lyric_index(lines, 0));

    std::vector<std::string> hots;
    if(api.hot_search(hots, err)) {
        printf("热搜 %zu 条", hots.size());
        for(size_t i = 0; i < hots.size() && i < 5; i++) printf(" %s", hots[i].c_str());
        printf("\n");
    } else {
        printf("热搜失败: %s\n", err.c_str());
    }

    std::vector<SongComment> comments;
    if(api.song_comments(first.id, 5, comments, err)) {
        printf("评论 %zu 条\n", comments.size());
        if(!comments.empty())
            printf("  第一条 %s: %s\n", comments[0].user.c_str(), comments[0].content.c_str());
    } else {
        printf("评论失败: %s\n", err.c_str());
    }

    std::string url;
    int duration_ms = 0;
    if(api.song_url(first.id, 320000, url, duration_ms, err))
        printf("播放链接 %d ms %s\n", duration_ms, url.substr(0, 80).c_str());
    else
        printf("播放链接失败: %s\n", err.c_str());

    return 0;
}

int main(int argc, char **argv) {
    for(int i = 1; i < argc; i++) {
        if(strcmp(argv[i], "--selftest") == 0) return run_selftest();
    }
    // 后台播放进程:由界面退出时 fork 出来,不初始化 LVGL/输入,只喂 ALSA。
    // 参数就是交接点(队列下标、毫秒)。
    if(argc >= 4 && strcmp(argv[1], "--bg-play") == 0)
        return app_run_background(atoi(argv[2]), atoi(argv[3]));

    linux_console_enter_graphics();
    const int backlight = backlight_current_percent();
    if(backlight > 0) backlight_set_percent(backlight);
    scan_fonts();

    lv_init();
    lv_tick_set_cb(tick_ms);

    const char *fb = default_framebuffer();
    prepare_framebuffer(fb);
    lv_display_t *disp = lv_linux_fbdev_create();
    lv_linux_fbdev_set_file(disp, fb);
    lv_display_set_resolution(disp, env_int("NETEASE_WIDTH", NETEASE_DEFAULT_WIDTH),
                              env_int("NETEASE_HEIGHT", NETEASE_DEFAULT_HEIGHT));
    if(getenv("NETEASE_FB_FORCE_REFRESH")) lv_linux_fbdev_set_force_refresh(disp, true);

    lv_freetype_init(512);
    app_create();

    const char *extra = getenv("NETEASE_INPUTS");
    input_start_list(extra && *extra ? extra : NETEASE_DEFAULT_EXTRA_INPUTS);
    const char *input = getenv("NETEASE_INPUT");
    input_start(input && *input ? input : NETEASE_DEFAULT_INPUT);

    const char *touch = getenv("NETEASE_TOUCH");
    if(!touch) touch = NETEASE_DEFAULT_TOUCH;
    lv_indev_t *touch_indev = nullptr;
    if(touch && *touch) touch_indev = lv_evdev_create(LV_INDEV_TYPE_POINTER, touch);
    // pointer indev 自己会发 CLICKED,挂在 indev 上就拿到了全屏的点击,
    // 不用管最后是哪个控件接住的。
    if(touch_indev) lv_indev_add_event_cb(touch_indev, touch_click_cb, LV_EVENT_CLICKED, nullptr);
    if(touch_indev)
        lv_indev_add_event_cb(touch_indev, touch_gesture_cb, LV_EVENT_GESTURE, nullptr);

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    while(!app_should_quit() && !g_signal_quit) {
        app_tick();
        lv_timer_handler();
        usleep(5000);
    }
    // 解码线程和下载线程都归各自模块持有,必须显式收掉:进程退出时静态对象析构,
    // 一个还 joinable 的 std::thread 会直接 terminate。顺便把 ALSA 环里的尾音放完。
    //
    // 交接顺序:先问要不要交给后台(读此刻的进度),再停播放器把 ALSA 放开,最后
    // fork --bg-play —— 反过来的话后台进程会和本进程抢同一个声卡,打不开。
    int bg_index = -1;
    int bg_ms = 0;
    const bool background = app_background_prepare(bg_index, bg_ms);
    player::stop();
    downloader::stop();
    if(background) app_background_launch(bg_index, bg_ms);
    // 正常退出(△ / 首页 Back、q):VT 留在图形模式交给启动器,不切回文字控制台、不写
    // 退出提示 —— 否则会先闪一帧控制台再被启动器覆盖。崩溃/信号那条路不走这里。
    linux_console_set_handoff(true);
    linux_console_restore();
    return 0;
}
