// 界面路由。两层:ui_browse(源选择 / 登录 / 媒体库 / 影片 / 详情)和 ui_player(播放)。
// 它们互不相识 —— ui_browse 只把「要播这个」挂起来,这里取走再去开 ui_player;播放结束
// 再让 ui_browse 把自己重建回来。
//
// STREAMPLAYER_PLAY=<视频路径> 走同一条路(ui_browse::play_local),用来在设备上自证
// 「解码 + 声卡 + 控制条 + 本地字幕」这条链路。
#include "app.h"

#include "font_manager.h"
#include "key_codes.h"
#include "net.h"
#include "settings.h"
#include "ui_browse.h"
#include "ui_player.h"
#include "voice_overlay.h"

#include <cstdlib>
#include <string>

static bool g_should_quit = false;
static lv_font_t *g_ui_font = nullptr;

const lv_font_t *app_font() {
    return g_ui_font ? g_ui_font : LV_FONT_DEFAULT;
}

// 小智语音浮层。本工程没有主题/字号缩放(版面就是照 1024×768 摆的),所以颜色取
// 界面里那套写死的深色值,px 留空按 1:1。
static voice_overlay::Style sp_voice_style() {
    voice_overlay::Style st;
    st.root = lv_screen_active();
    st.font = g_ui_font;
    st.bg = lv_color_hex(0x101b25);
    st.fg = lv_color_hex(0xeaf1f8);
    st.muted = lv_color_hex(0x9aa4b2);
    st.screen_w = lv_display_get_horizontal_resolution(nullptr);
    st.screen_h = lv_display_get_vertical_resolution(nullptr);
    st.bottom = st.screen_h;
    return st;
}

static void load_fonts() {
    const char *dir = getenv("PJOURNAL_FONT_DIR");
    if(dir && *dir) {
        g_fonts.scan(dir);
    } else {
        g_fonts.scan(home_dir() + "/.fonts");
        if(g_fonts.fonts().empty()) g_fonts.scan("/usr/share/fonts");
    }
    std::string path;
    const char *env = getenv("STREAMPLAYER_FONT");
    if(env && *env) path = env;
    if(path.empty())
        for(const auto &f : g_fonts.fonts())
            if(g_fonts.supports_cjk(f.path)) {
                path = f.path;
                break;
            }
    if(path.empty()) path = g_fonts.default_font_path();
    int size = g_settings.ui_font_size();
    if(size <= 0) size = 24;
    g_ui_font = g_fonts.load(path, size);
}

void app_create() {
    load_fonts();
    ui_browse::open(lv_screen_active());
    const char *path = getenv("STREAMPLAYER_PLAY");
    if(!path || !*path) return;
    const char *title = getenv("STREAMPLAYER_PLAY_TITLE");
    const char *subtitle = getenv("STREAMPLAYER_SUB");
    ui_browse::play_local(path, title && *title ? title : std::string(),
                          subtitle && *subtitle ? c1::read_file(subtitle, 1 << 20) : std::string());
}

// 两个子视图各自的调度:互不相识,只认「谁现在是活的」。
static void tick_views() {
    if(ui_player::active()) {
        ui_player::tick();
        if(ui_player::finished()) {
            ui_player::close();
            ui_browse::resume();
        }
        return;
    }
    if(!ui_browse::active()) return;
    ui_browse::tick();
    ui_player::Request request;
    if(ui_browse::take_play(&request)) ui_player::open(lv_screen_active(), std::move(request));
}

void app_tick() {
    tick_views();
    // 小智语音浮层。两个子视图都是往屏上现建自己的 root_,会盖在浮层上面,所以每帧
    // 都重新抬一次 —— 已经在最上面时 lv_obj_move_foreground 会直接返回,几乎不花钱。
    voice_overlay::tick(sp_voice_style());
    voice_overlay::raise();
}

bool app_should_quit() {
    return g_should_quit;
}

void app_request_quit() {
    g_should_quit = true;
}

bool app_is_main_screen() {
    // 播放视图算子界面,Ctrl+Q 只能在浏览栈的最外层退出去。
    if(ui_player::active()) return false;
    return ui_browse::active() && ui_browse::at_root();
}

void app_handle_key(int key) {
    // 小智语音浮层挂着时,Esc 先收它。
    if(voice_overlay::handle_key(key)) return;
    // app 里不做电源菜单(既定约定):长按 ✕ 出来的 KEY_POWER 直接吞掉。
    if(key == KEY_POWER) return;
    if(key == KEY_BACK_TO_LAUNCHER) {
        g_should_quit = true;
        return;
    }
    if(ui_player::active()) {
        ui_player::handle_key(key);
        return;
    }
    // 浏览栈自己判断这个键吃不吃;不吃(比如源选择页上的 Esc)= 退 app 回启动器。
    if(ui_browse::active() && ui_browse::handle_key(key)) return;
    if(key == 27) g_should_quit = true;
}

void app_tap(int x, int y, lv_obj_t *obj) {
    if(ui_player::active()) {
        ui_player::tap(x, y, obj);
        return;
    }
    if(ui_browse::active()) ui_browse::tap(x, y, obj);
}
