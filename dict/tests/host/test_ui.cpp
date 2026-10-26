// 界面层的主机侧冒烟测试。
//
// 设备上那个 app 在这台机器上起不来(lv_conf.h 里只开了 fbdev/evdev,没有 SDL),
// 所以「四屏挤不挤、切屏对不对、查完词正文有没有落进画布、改字号会不会重排」这些
// 只能在这里先看一遍再上设备。做法是自己造一块 1024×768 的显示接上 LVGL,然后
// 照设备上主循环的次序推每一圈:
//
//     app_tick()     排空按键队列与工作线程投回来的闭包
//     ui_tick()      提示条过期、搜索屏发现装载完成
//     lv_timer_handler()  真正出像素
//
// 每屏的整帧从 flush 回调里拷出来写成 PNG。链的是 dict_ui(整个界面层)+ lvgl +
// freetype —— 和 app 用的是同一批目标文件,不是另抄一份。
//
//   ./dict_ui_smoke "/media/sf_share/万象指掌" 一 --out /tmp/ui
//
// 产物:
//   /tmp/ui-1-library.png              词典屏
//   /tmp/ui-2-search-loading.png       搜索屏(内嵌字体还在装那一段)
//   /tmp/ui-2b-settings-loading.png    设置屏(同上,诊断那几行该说「还在装」)
//   /tmp/ui-3-search-loading-cands.png 搜索屏 + 候选(同上,证明候选不问字体)
//   /tmp/ui-4-search-cands.png         搜索屏 + 候选(字体装完之后)
//   /tmp/ui-5-entry.png                词条屏
//   /tmp/ui-6-entry-zoom.png           词条屏(改大字号重排后)
//   /tmp/ui-7-entry-miss.png           查不到的词
//   /tmp/ui-8-settings.png             设置屏

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include <unistd.h>

#include <lvgl.h>
#include <src/libs/freetype/lv_freetype.h>

#include "app.h"
#include "dict/dict_session.h"
#include "dict/dictionary.h"
#include "settings.h"
#include "ui.h"
#include "ui_dict.h"
#include "ui_entry.h"
#include "ui_search.h"
#include "util.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

namespace {

constexpr int kW = 1024;
constexpr int kH = 768;

// 拷出来的一整帧。LVGL 的 ARGB8888 在内存里是 B,G,R,A,写 PNG 时才换成 R,G,B,A。
uint8_t *g_frame = nullptr;
std::vector<uint8_t> g_drawbuf;

uint32_t tick_ms() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL);
}

void flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map) {
    const int w = lv_area_get_width(area);
    const int h = lv_area_get_height(area);
    const int src_stride = lv_draw_buf_width_to_stride((uint32_t)w, LV_COLOR_FORMAT_ARGB8888);
    const int dst_stride = kW * 4;
    for(int y = 0; y < h; ++y) {
        const int dy = area->y1 + y;
        if(dy < 0 || dy >= kH) continue;
        const int dx = area->x1;
        if(dx < 0 || dx + w > kW) continue;
        std::memcpy(g_frame + (size_t)dy * dst_stride + (size_t)dx * 4,
                    px_map + (size_t)y * src_stride, (size_t)w * 4);
    }
    lv_display_flush_ready(disp);
}

void dump(const std::string &path) {
    if(g_frame == nullptr) return;
    std::vector<uint8_t> rgba((size_t)kW * kH * 4);
    for(int y = 0; y < kH; ++y) {
        const uint8_t *src = g_frame + (size_t)y * kW * 4;
        uint8_t *dst = rgba.data() + (size_t)y * kW * 4;
        for(int x = 0; x < kW; ++x, src += 4, dst += 4) {
            dst[0] = src[2];  // B,G,R,A → R,G,B,A
            dst[1] = src[1];
            dst[2] = src[0];
            dst[3] = src[3];
        }
    }
    if(stbi_write_png(path.c_str(), kW, kH, 4, rgba.data(), kW * 4) == 0)
        std::fprintf(stderr, "写不出 %s\n", path.c_str());
    else
        std::printf("  写出 %s\n", path.c_str());
}

// 转 ms 毫秒。done() 为真就提前收 —— 用来等后台线程的活(装载、查词、重排)。
template <typename F>
bool pump(int ms, F done) {
    const uint32_t until = tick_ms() + (uint32_t)ms;
    for(;;) {
        app_tick();
        ui_tick();
        lv_timer_handler();
        if(done()) return true;
        if((int32_t)(until - tick_ms()) <= 0) return false;
        usleep(2000);
    }
}

void pump(int ms) { pump(ms, [] { return false; }); }

// 「后台不忙了」为止。
bool settle(int ms) { return pump(ms, [] { return !ui_dict::busy(); }); }

// 等词典装载完,顺带把阶段名打出来 —— 卡住时至少知道卡在哪一步。
bool wait_ready(int ms) {
    const uint32_t until = tick_ms() + (uint32_t)ms;
    std::string last;
    for(;;) {
        app_tick();
        ui_tick();
        lv_timer_handler();
        if(ui_dict::ready() || !ui_dict::error().empty()) return true;
        if(ui_dict::stage() != last) {
            last = ui_dict::stage();
            std::printf("  [%s]\n", last.c_str());
        }
        if((int32_t)(until - tick_ms()) <= 0) return false;
        usleep(2000);
    }
}

}  // namespace

int main(int argc, char **argv) {
    std::string dir = argc > 1 ? argv[1] : "/media/sf_share/万象指掌";
    std::string key = argc > 2 ? argv[2] : "一";
    std::string out = "/tmp/ui";
    for(int i = 3; i < argc; ++i) {
        if(std::strcmp(argv[i], "--out") == 0 && i + 1 < argc) out = argv[++i];
    }

    // 别踩用户真的设置目录:把 HOME 挪到临时目录,词典目录用绝对路径塞进设置。
    char home_tmpl[] = "/tmp/dict-ui-home-XXXXXX";
    const char *home = mkdtemp(home_tmpl);
    if(home != nullptr) setenv("HOME", home, 1);

    g_drawbuf.assign((size_t)kW * kH * 4, 0);
    g_frame = (uint8_t *)std::calloc((size_t)kW * kH * 4, 1);
    if(g_frame == nullptr) return 1;

    lv_init();
    lv_tick_set_cb(tick_ms);
    lv_freetype_init(512);

    lv_display_t *disp = lv_display_create(kW, kH);
    lv_display_set_flush_cb(disp, flush_cb);
    lv_display_set_buffers(disp, g_drawbuf.data(), nullptr, g_drawbuf.size(),
                           LV_DISPLAY_RENDER_MODE_FULL);

    g_settings.begin();
    // 库目录是「装着词典目录的那个目录」—— dict::scan_dictionaries() 扫的是它下面的
    // 一级子目录。命令行上给的多半是词典目录本身,那就往上退一层。
    std::string lib = dir;
    while(lib.size() > 1 && lib.back() == '/') lib.pop_back();
    if(dict::scan_dictionaries(lib).empty()) {
        const size_t slash = lib.find_last_of('/');
        if(slash != std::string::npos && slash > 0) lib = lib.substr(0, slash);
    }
    g_settings.set_own("dict_dir", lib);
    g_settings.set_own("entry_font_size", "24");

    const std::vector<dict::Dictionary> found = dict::scan_dictionaries(lib);
    std::printf("词典库 %s,扫到 %zu 部\n", lib.c_str(), found.size());
    for(const dict::Dictionary &d : found)
        std::printf("  %s%s\n", d.name.c_str(), d.ok() ? "" : "(打不开)");
    if(found.empty()) {
        std::fprintf(stderr, "这个库目录里没有词典\n");
        return 2;
    }

    app_create();

    std::printf("开始装载…\n");
    if(!wait_ready(600000)) {
        std::fprintf(stderr, "等了十分钟还没打开完(最后阶段:%s)\n", ui_dict::stage().c_str());
        return 1;
    }
    if(!ui_dict::ready()) {
        std::fprintf(stderr, "词典没打开:%s\n", ui_dict::error().c_str());
        return 1;
    }
    // 装载拆两段:索引一好 ready() 就为真,而内嵌字体那十几秒这时通常还没跑完。
    // 「装字体的时候搜索屏已经能用」全靠这一点,所以在这里当场验一下 —— 这一刻
    // fonts_ready() 必须还是假的(两个闭包一前一后投回来,字体那段在后面)。
    std::printf("索引就绪(字体 %s)\n", ui_dict::fonts_ready() ? "也已装完" : "还在装");
    if(ui_dict::fonts_ready())
        std::fprintf(stderr, "警告:这一版采样晚了,没看到「索引好了、字体还在装」那一段\n");

    // 1. 词典屏。
    app_key('2');
    pump(300);
    dump(out + "-1-library.png");

    // 2. 装字体期间的搜索屏。这一帧就是拆两段的意义所在:标题栏右边写着「内嵌字体
    //    装载中…」,而输入框和候选表这时已经能用了。
    app_key('1');
    pump(300);
    dump(out + "-2-search-loading.png");

    // 2b. 同一段的设置屏 —— 诊断那几行这时读不到 Session 的数(字体那一段工作线程
    //     正在写),该显示「还在装」而不是旧值或者乱码。
    app_key('3');
    pump(300);
    dump(out + "-2b-settings-loading.png");
    app_key('1');
    pump(300);

    // 3. 同一段里问一次候选 —— 候选只读 mdx,内嵌字体还在装也该照出。这一条是
    //    「搜索屏在字体那十几秒里真能用」的硬证据,不是只看画面。
    std::printf("问候选时字体 %s\n",
                ui_dict::fonts_ready() ? "已装完" : "还在装(候选照样出得来)");
    ui_search::set_query(key);
    pump(300);
    std::printf("候选首条:%s\n", ui_search::selected().c_str());
    dump(out + "-3-search-loading-cands.png");

    // 4. 等字体装完,再看一眼(标题栏该从「内嵌字体装载中…」变回词条数)。
    if(!settle(600000)) std::fprintf(stderr, "字体装载一直没落地\n");
    pump(300);
    std::printf("装载完成,正文字号 %d,内嵌字体 %zu 支\n", ui_dict::font_px(),
                ui_dict::session() != nullptr ? ui_dict::session()->font_faces() : 0);
    dump(out + "-4-search-cands.png");

    // 5. 回车查词 → 词条屏。候选表里光标停的就是键盘上真正会查的那条。
    app_key('\n');
    pump(300);
    if(!settle(120000)) std::fprintf(stderr, "查词一直没落地\n");
    pump(300);
    std::printf("词条:%s(查到 %s)\n", ui_entry::current_key().c_str(),
                ui_dict::lookup_found() ? "是" : "否");
    dump(out + "-5-entry.png");

    // 6. 放大一号字号 → 重排。
    app_key('=');
    if(!settle(120000)) std::fprintf(stderr, "重排一直没落地\n");
    pump(300);
    std::printf("字号改成 %d\n", ui_dict::font_px());
    dump(out + "-6-entry-zoom.png");

    // 7. 查一个查不到的词,看那句「没有…」画得对不对。这里不能靠搜索屏回车 ——
    // 候选表空的时候回车是按规矩什么都不做的(输入还没匹配上任何一个词),词条
    // 屏压根收不到这次查询。直接问词条屏。
    ui_entry::lookup("zzzzzz");
    ui_go(UiScreen::Entry);
    pump(300);
    if(!settle(60000)) std::fprintf(stderr, "空查一直没落地\n");
    pump(300);
    std::printf("查 zzzzzz:查到 %s\n", ui_dict::lookup_found() ? "是" : "否");
    dump(out + "-7-entry-miss.png");

    // 8. 设置屏(诊断那几行要显示「索引 xx ms;字体 xx ms」两段分开的耗时)。
    app_key('3');
    pump(300);
    dump(out + "-8-settings.png");

    ui_dict::shutdown();
    std::printf("完\n");
    return 0;
}
