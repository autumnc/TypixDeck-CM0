// lvglterm 的主程序:TypixDeck 上的终端。
//
// 一件事得先说清楚 —— **fork 的时机**。Pty::spawn() 要 fork,而 fork 之后子进程里只
// 能碰系统调用(碰分配器就可能卡在别的线程正握着的锁上)。所以 spawn() 必须排在
// lv_init() 之后、**任何线程起来之前**:input_start* 会起 evdev 线程,typix_ime 的
// begin() 会建 lv_timer 并开 socket,两个都排在它后面。这也是不用 posix_spawn 的原因
// —— posix_spawn 做不了「先 setsid 再 TIOCSCTTY」,少了那步 Ctrl+C 就不是 SIGINT。

#include "input.h"
#include "keymap.h"
#include "pty.h"
#include "settings_ui.h"
#include "term_settings.h"
#include "term_theme.h"
#include "term_ui.h"
#include "voice_overlay.h"
#include "vt.h"

#include "backlight.h"
#include "typix_ime.h"
#include "font_manager.h"
#include "linux_console.h"

#include <lvgl.h>
#include <src/drivers/display/fb/lv_linux_fbdev.h>
#include <src/libs/freetype/lv_freetype.h>

#include <clocale>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <linux/fb.h>
#include <locale.h>
#include <pwd.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

#ifndef LVGLTERM_DEFAULT_WIDTH
#define LVGLTERM_DEFAULT_WIDTH 1024
#endif
#ifndef LVGLTERM_DEFAULT_HEIGHT
#define LVGLTERM_DEFAULT_HEIGHT 768
#endif
#ifndef LVGLTERM_DEFAULT_INPUT
#define LVGLTERM_DEFAULT_INPUT "/dev/input/event0"
#endif
#ifndef LVGLTERM_DEFAULT_EXTRA_INPUTS
#define LVGLTERM_DEFAULT_EXTRA_INPUTS ""
#endif

namespace {

term::Pty g_pty;
term::Vt *g_vt = nullptr;
term::TermUi g_ui;
term::SettingsUi g_settings_ui;
bool g_quit = false;

constexpr int kMenuCount = 4;
const char *const kMenuItems[kMenuCount] = {
    "返回启动器(关闭会话)",
    "设置",
    "清屏",
    "快捷键说明",
};

lv_obj_t *g_menu = nullptr;
lv_obj_t *g_menu_rows[kMenuCount] = {};
int g_menu_sel = 0;
bool g_menu_visible = false;

lv_obj_t *g_help = nullptr;
bool g_help_visible = false;

std::string g_ime_sig;
std::string g_status_sig;
void update_ime_bar();
void update_status();

// 界面字体(小一号那支)。字体在 main()/reload_fonts() 里按设置加载,加载完往这儿
// 挂一份 —— 小智浮层量字宽要它。
lv_font_t *g_ui_font = nullptr;

// 被 kill 掉也要把 VT 从图形模式恢复回去,否则退出后那块控制台一直黑着。
volatile sig_atomic_t g_signal_quit = 0;
void on_signal(int) { g_signal_quit = 1; }

uint32_t tick_ms() {
    timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL);
}

// 当前用户的家目录。~/.fonts 从这里接出去,不写死 /root —— 那只有 root 进得去,
// 换个用户跑就全线失效。
std::string home_dir() {
    if(const char *home = getenv("HOME"); home && *home) return home;
    if(struct passwd *pw = getpwuid(getuid())) return pw->pw_dir;
    return "/";
}

const char *env_or(const char *name, const char *fallback) {
    const char *v = getenv(name);
    return (v && *v) ? v : fallback;
}

int env_int(const char *name, int fallback) {
    const char *v = getenv(name);
    if(!v || !*v) return fallback;
    char *end = nullptr;
    const long parsed = strtol(v, &end, 10);
    if(end == v || parsed <= 0 || parsed > 10000) return fallback;
    return (int)parsed;
}

// fbdev 驱动起来之前把屏幕抹黑。不抹的话上电时 framebuffer 里是上一次的残留,
// 第一帧画完之前会闪一下旧画面。
void prepare_framebuffer(const char *path) {
    const int fd = open(path, O_RDWR | O_CLOEXEC);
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

void scan_fonts() {
    if(const char *dir = getenv("LVGLTERM_FONT_DIR"); dir && *dir) {
        g_fonts.scan(dir);
        return;
    }
    // 先扫当前用户的 ~/.fonts,没有再退到系统的。
    g_fonts.scan(home_dir() + "/.fonts");
    if(!g_fonts.fonts().empty()) return;
    g_fonts.scan("/usr/share/fonts");
}

// ---------------------------------------------------------------- 终端菜单/帮助

void refresh_menu_selection() {
    const term::TermTheme &th = term::theme_current();
    for(int i = 0; i < kMenuCount; ++i) {
        if(!g_menu_rows[i]) continue;
        const bool sel = i == g_menu_sel;
        const std::string text = std::string(sel ? "▶ " : "  ") + kMenuItems[i];
        lv_label_set_text(g_menu_rows[i], text.c_str());
        lv_obj_set_style_text_color(g_menu_rows[i],
                                    lv_color_hex(sel ? th.cursor : th.panel_fg), 0);
    }
}

void build_menu() {
    if(!g_ui_font) return;
    const term::TermTheme &th = term::theme_current();
    const int line_h = (int)lv_font_get_line_height(g_ui_font);
    const int pad = 20;
    const int w = 560;
    const int title_h = line_h + 16;
    const int row_h = line_h + 12;
    const int h = 10 + title_h + kMenuCount * row_h + 16;

    g_menu = lv_obj_create(lv_screen_active());
    lv_obj_set_size(g_menu, w, h);
    lv_obj_align(g_menu, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_radius(g_menu, 8, 0);
    lv_obj_set_style_border_width(g_menu, 2, 0);
    lv_obj_set_style_border_color(g_menu, lv_color_hex(th.panel_fg), 0);
    lv_obj_set_style_bg_color(g_menu, lv_color_hex(th.panel_bg), 0);
    lv_obj_set_style_bg_opa(g_menu, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(g_menu, 0, 0);
    lv_obj_set_style_shadow_width(g_menu, 0, 0);
    lv_obj_remove_flag(g_menu, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(g_menu, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *title = lv_label_create(g_menu);
    lv_label_set_text(title, "终端菜单");
    lv_obj_set_style_text_font(title, g_ui_font, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(th.status), 0);
    lv_obj_set_pos(title, pad, 10);

    for(int i = 0; i < kMenuCount; ++i) {
        g_menu_rows[i] = lv_label_create(g_menu);
        lv_obj_set_style_text_font(g_menu_rows[i], g_ui_font, 0);
        lv_obj_set_pos(g_menu_rows[i], pad, 10 + title_h + i * row_h);
    }
    g_menu_sel = 0;
    refresh_menu_selection();
}

void build_help() {
    if(!g_ui_font) return;
    const term::TermTheme &th = term::theme_current();
    static const char *const lines[] = {
        "F10          终端菜单",
        "Ctrl+Shift+/ 快捷键说明",
        "Ctrl+空格    输入法开关",
        "Shift+↑↓     回看",
        "PgUp/PgDn    发给 shell",
        "Esc          发给 shell",
        "长按 △       设置",
        "",
        "任意键关闭",
    };
    const int n = (int)(sizeof(lines) / sizeof(lines[0]));
    const int line_h = (int)lv_font_get_line_height(g_ui_font);
    const int pad = 20;
    const int w = 520;
    const int title_h = line_h + 16;
    const int h = 10 + title_h + n * line_h + 16;

    g_help = lv_obj_create(lv_screen_active());
    lv_obj_set_size(g_help, w, h);
    lv_obj_align(g_help, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_radius(g_help, 8, 0);
    lv_obj_set_style_border_width(g_help, 2, 0);
    lv_obj_set_style_border_color(g_help, lv_color_hex(th.panel_fg), 0);
    lv_obj_set_style_bg_color(g_help, lv_color_hex(th.panel_bg), 0);
    lv_obj_set_style_bg_opa(g_help, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(g_help, 0, 0);
    lv_obj_set_style_shadow_width(g_help, 0, 0);
    lv_obj_remove_flag(g_help, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(g_help, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *title = lv_label_create(g_help);
    lv_label_set_text(title, "快捷键说明");
    lv_obj_set_style_text_font(title, g_ui_font, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(th.status), 0);
    lv_obj_set_pos(title, pad, 10);

    for(int i = 0; i < n; ++i) {
        lv_obj_t *l = lv_label_create(g_help);
        lv_label_set_text(l, lines[i]);
        lv_obj_set_style_text_font(l, g_ui_font, 0);
        lv_obj_set_style_text_color(l, lv_color_hex(th.panel_fg), 0);
        lv_obj_set_pos(l, pad, 10 + title_h + i * line_h);
    }
}

// 字体/主题变了就整块重建:浮层的字号和配色都跟着设置走。
void build_overlays() {
    g_menu_visible = false;
    g_help_visible = false;
    if(g_menu) {
        lv_obj_delete(g_menu);
        g_menu = nullptr;
    }
    for(auto &row : g_menu_rows) row = nullptr;
    if(g_help) {
        lv_obj_delete(g_help);
        g_help = nullptr;
    }
    build_menu();
    build_help();
}

void show_menu() {
    if(!g_menu) return;
    g_menu_visible = true;
    lv_obj_remove_flag(g_menu, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(g_menu);
}

void hide_menu() {
    if(!g_menu) return;
    lv_obj_add_flag(g_menu, LV_OBJ_FLAG_HIDDEN);
    g_menu_visible = false;
}

void show_help() {
    if(!g_help) return;
    g_help_visible = true;
    lv_obj_remove_flag(g_help, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(g_help);
}

void hide_help() {
    if(!g_help) return;
    lv_obj_add_flag(g_help, LV_OBJ_FLAG_HIDDEN);
    g_help_visible = false;
}

void clear_screen() {
    if(!g_vt) return;
    g_vt->feed("\033[2J\033[H", 7);
    g_vt->scroll_to_bottom();
    g_ui.invalidate_all();
}

void activate_menu_item() {
    switch(g_menu_sel) {
    case 0:
        hide_menu();
        g_quit = true;
        return;
    case 1:
        hide_menu();
        g_settings_ui.show();
        return;
    case 2:
        hide_menu();
        clear_screen();
        return;
    case 3:
        hide_menu();
        show_help();
        return;
    default: return;
    }
}

void handle_menu_key(int key) {
    switch(key) {
    case term::kAppKeyUp:
        g_menu_sel = (g_menu_sel + kMenuCount - 1) % kMenuCount;
        refresh_menu_selection();
        break;
    case term::kAppKeyDown:
        g_menu_sel = (g_menu_sel + 1) % kMenuCount;
        refresh_menu_selection();
        break;
    case '\n':
    case '\r':
    case term::kAppKeyCtrlEnter: activate_menu_item(); break;
    case 27:
    case term::kKeyF10: hide_menu(); break;
    default: break;  // 菜单开着时其它键一律吞掉
    }
}

// ---------------------------------------------------------------- 字体重载

// 配置里留空就是这个(和以前 LVGLTERM_FONT 没设时的行为一样)。
std::string resolve_font_path(const std::string &p) {
    return p.empty() ? home_dir() + "/.fonts/Go-LavaPropo-NF-R.ttf" : p;
}

int ui_size_for(const term::TermSettings &st) {
    int n = st.ui_font_size ? st.ui_font_size : st.font_size * 3 / 5;
    return n < 8 ? 8 : n;
}

// 粗体/斜体:配置里给了字面就用那个文件 —— 按 Normal 载入,因为文件本身就是设计成
// 粗/斜的那一款;没给就拿正文那份让 FreeType 合成。
lv_font_t *load_styled_font(FontStyle style, int size) {
    const term::TermSettings &st = term::term_settings();
    const std::string &p = style == FontStyle::Bold ? st.font_bold_path : st.font_italic_path;
    return p.empty() ? g_fonts.load_styled(g_fonts.current_path(), size, style)
                     : g_fonts.load_styled(p, size, FontStyle::Normal);
}

// 这套字体真能载入吗。access() 只说明读得动,垃圾文件改名成 .ttf 也过得了它,
// 而 reload_fonts() 里 clear() 之后没字体可画屏就废了 —— 所以动旧的之前先问一句。
bool font_loadable(const std::string &path, int size) {
    lv_font_t *f = lv_freetype_font_create(path.c_str(), LV_FREETYPE_FONT_RENDER_MODE_BITMAP,
                                           (uint32_t)size, LV_FREETYPE_FONT_STYLE_NORMAL);
    if(!f) return false;
    lv_freetype_font_delete(f);
    return true;
}

// 按当前设置把整套字体(正文 / 界面 / 粗 / 斜)重新加载,并把界面上的指针全换掉。
//
// **必须在同一轮主循环内、下一次 lv_timer_handler() 之前跑完**:clear() 一调,旧的
// lv_font_t* 就悬空了,中间只要绘制一次就踩野指针。所以它只从按键处理里同步调。
void reload_fonts(bool primary_changed) {
    term::TermSettings &st = term::term_settings();
    const int size = st.font_size;
    const int ui_size = ui_size_for(st);

    // 新主字体载不动就整个放弃、保持现状 —— 宁可这次改动不生效,也不能把屏搞空。
    std::string primary = resolve_font_path(st.font_path);
    if(!font_loadable(primary, size)) {
        primary = g_fonts.default_font_path();
        if(primary.empty() || !font_loadable(primary, size)) {
            fprintf(stderr, "lvglterm: 换不了字体,保持原来的\n");
            return;
        }
        st.font_path.clear();  // 读不了的路径别一直留在文件里
    }

    g_fonts.clear();
    if(primary_changed) g_fonts.reset_fallbacks();

    // 正文先加载:回退链是第一次 create() 时按主字体定死的(见 font_manager.cpp)。
    lv_font_t *font = g_fonts.load(primary, size);
    if(!font) return;
    lv_font_t *ui_font = g_fonts.load(primary, ui_size);
    if(!ui_font) ui_font = font;
    lv_font_t *bold = load_styled_font(FontStyle::Bold, size);
    lv_font_t *italic = load_styled_font(FontStyle::Italic, size);

    g_ui.set_fonts(font, ui_font, bold, italic);
    g_settings_ui.set_font(ui_font);
    g_ui_font = ui_font;
    g_vt->resize(g_ui.cols(), g_ui.rows());
    g_pty.set_winsize(g_ui.cols(), g_ui.rows());
    g_ui.invalidate_all();
    build_overlays();
    g_ime_sig.clear();
    g_status_sig.clear();
    update_ime_bar();
    update_status();
}

// 设置界面改了一项之后,把改动落到该落的地方。
void apply_setting_change(term::SettingChange ch) {
    const term::TermSettings &st = term::term_settings();
    switch(ch) {
    case term::SettingChange::FontFamily: reload_fonts(true); break;
    case term::SettingChange::FontStyle:
    case term::SettingChange::FontSize: reload_fonts(false); break;
    case term::SettingChange::Theme:
        // 格子里存的是调色板索引,换张表屏上已有的内容就跟着变色了,不用 shell 重画。
        g_ui.refresh_theme();
        g_settings_ui.refresh_theme();
        build_overlays();
        break;
    case term::SettingChange::Cursor:
        g_ui.set_cursor_style(st.cursor_style, st.cursor_blink);
        break;
    case term::SettingChange::Scrollback:
        g_vt->set_scrollback_limit((size_t)st.scrollback);
        break;
    case term::SettingChange::None: break;
    }
}

std::string first_utf8_char(const std::string &s) {
    if(s.empty()) return std::string();
    const unsigned char c = (unsigned char)s[0];
    size_t n = 1;
    if(c >= 0xf0) n = 4;
    else if(c >= 0xe0) n = 3;
    else if(c >= 0xc0) n = 2;
    if(n > s.size()) n = s.size();
    return s.substr(0, n);
}

// 给 pty 里那个 shell 用的路径。子进程那边只能用 execv(不能 execvp,PATH 搜索要
// malloc),所以这里得把完整路径定下来。
std::string shell_path() {
    if(const char *s = getenv("LVGLTERM_SHELL"); s && *s) return s;
    if(struct passwd *pw = getpwuid(getuid())) {
        if(pw->pw_shell && *pw->pw_shell) return pw->pw_shell;
    }
    return std::string();
}

// ---------------------------------------------------------------- 输入法浮层

void update_ime_bar() {
    TypixIme &ime = typix_ime();
    std::string preedit;
    std::vector<std::string> cands;
    int hi = -1;
    if(ime.active() && ime.composing()) {
        preedit = ime.composition();
        cands = ime.candidates();
        hi = ime.highlight_index();
    }
    // 每圈都调 lv_label_set_text 会白白标脏、每帧重排一遍候选条,所以先比一遍内容。
    std::string sig = preedit;
    sig += '\x1f';
    for(const auto &c : cands) {
        sig += c;
        sig += '\x1e';
    }
    sig += std::to_string(hi);
    if(sig == g_ime_sig) return;
    g_ime_sig = sig;
    g_ui.set_ime(preedit, cands, hi);
}

// 右上角角标。输入法没开时整个收掉 —— 终端大部分时间都是英文,常驻一个 [EN]
// 只是碍眼;角标出现本身就是「中文已就绪」的提示。
void update_status() {
    TypixIme &ime = typix_ime();
    std::string text;
    if(ime.active()) {
        if(ime.english()) {
            text = "[英]";
        } else {
            std::string name = first_utf8_char(ime.schema_name());
            if(name.empty()) name = "中";  // 方案名拿不到时退回原来的 [中]
            text = "[" + name + "]" + (ime.fullwidth() ? "全" : "半") +
                   (ime.trad() ? "繁" : "简");
        }
    }
    if(text == g_status_sig) return;
    g_status_sig = text;
    g_ui.set_status(text, !text.empty());
}

// △ 长按进设置时,短按那一下的 Esc 会先到(input.cpp 里按下就发)。那一下正好也当成
// 「关闭设置」的键 —— 于是同一个长按会先后送来 Esc(关)和 kKeySettings(开),设置
// 被关了又立刻弹回来。关掉之后这么短的一段时间里不理 kKeySettings 就挡住了。
constexpr uint32_t kSettingsReopenGuardMs = 600;
uint32_t g_settings_closed_at = 0;

// 小智语音浮层。挂屏幕上、画布之上;颜色借终端主题里「面板」那一对(候选条/OSD
// 用的就是它),不另立一套。下沿让开候选条的高度:那条带子也在屏底,压上去就看不
// 见候选字了。
static voice_overlay::Style term_voice_style() {
    const term::TermTheme &th = term::theme_current();
    voice_overlay::Style st;
    st.root = lv_screen_active();
    st.font = g_ui_font;
    st.bg = lv_color_hex(th.panel_bg);
    st.fg = lv_color_hex(th.panel_fg);
    st.muted = lv_color_hex(th.status);
    st.screen_w = lv_display_get_horizontal_resolution(nullptr);
    st.screen_h = lv_display_get_vertical_resolution(nullptr);
    st.bottom = st.screen_h - g_ui.ime_reserve();
    st.blocked = [] {
        return g_settings_ui.visible() || g_menu_visible || g_help_visible;
    };
    return st;
}

}  // namespace

// 输入线程把按键丢过来(action_handle_key 跑在主线程)。
extern "C" void app_handle_key(int key) {
    if(key <= 0 || !g_vt) return;
    TypixIme &ime = typix_ime();

    // ---- 设置界面开着:键全归它,输入法/回看/pty 一律不碰 ----
    if(g_settings_ui.visible()) {
        term::SettingChange ch = term::SettingChange::None;
        if(g_settings_ui.handle_key(key, ch)) {
            apply_setting_change(ch);
            return;
        }
        // 关:有改动就落盘,然后把终端画面恢复出来。
        if(g_settings_ui.dirty()) {
            if(!term::settings_save(term::settings_path()))
                fprintf(stderr, "lvglterm: 设置写不进 %s\n", term::settings_path().c_str());
            g_settings_ui.clear_dirty();
        }
        g_settings_ui.hide();
        g_settings_closed_at = tick_ms();
        g_ui.invalidate_all();
        update_ime_bar();
        update_status();
        return;
    }

    // 帮助浮层上写着「任意键关闭」,就真的任意键都关。
    if(g_help_visible) {
        hide_help();
        return;
    }

    if(g_menu_visible) {
        handle_menu_key(key);
        return;
    }

    // 小智语音浮层挂着时,Esc 先收它(不然那一下会当成终端里的 Esc 发给 shell)。
    if(voice_overlay::handle_key(key)) return;

    // F10 打开菜单,不进 shell。
    if(key == term::kKeyF10) {
        show_menu();
        return;
    }

    // △ 长按(kKeySettings)进设置。短按是 Esc,那条路在 input.cpp 里就发完了,
    // 走到这儿说明是按满了阈值的那一下。
    if(key == term::kKeySettings) {
        if(tick_ms() - g_settings_closed_at < kSettingsReopenGuardMs) return;
        g_settings_ui.show();
        return;
    }

    // ---- 长按补出来的符号(kKeyHoldBase + 符号)----
    // 按下时那个字母已经先走了一趟:输入法开着(且不在英文直通档)的话它进了 rime 的
    // 组字串,终端里根本没有可抹的字符,整条丢掉;否则补一个退格把它抹掉再打符号。
    if(key >= term::kKeyHoldBase) {
        if(ime.active() && !ime.english()) return;
        g_pty.write(std::string(1, '\x7f'));
        g_pty.write(std::string(1, (char)(key - term::kKeyHoldBase)));
        return;
    }

    // ---- 退出 / 背光:这几颗不进 shell ----
    if(key == term::kKeyQuit) {
        g_quit = true;
        return;
    }
    if(key == term::kKeyBacklightUp || key == term::kKeyBacklightDown) {
        if(backlight_available()) {
            int pct = backlight_current_percent();
            pct += (key == term::kKeyBacklightUp) ? 10 : -10;
            if(pct < 5) pct = 5;
            if(pct > 100) pct = 100;
            backlight_set_percent(pct);
            g_ui.show_osd("亮度 " + std::to_string(pct) + "%", lv_tick_get());
        }
        return;
    }

    // ---- 回看 ----
    if(const int lines = term::scroll_lines(key, g_vt->rows())) {
        g_vt->scroll_view(lines);
        return;
    }

    if(key == term::kAppKeyHelp) {
        show_help();
        return;
    }

    // ---- 输入法自己的开关 ----
    if(key == term::kAppKeyImeToggle) {
        ime.toggle();
        update_status();
        return;
    }
    if(key == term::kAppKeyImSwitch) {
        ime.switch_schema();
        update_status();
        return;
    }
    if(ime.active()) {
        if(key == term::kAppKeyFullwidthToggle) {
            ime.toggle_fullwidth();
            update_status();
            return;
        }
        if(key == term::kAppKeyTradToggle) {
            ime.toggle_trad();
            update_status();
            return;
        }
        if(key == term::kAppKeyLShiftTap) {
            ime.toggle_english();
            update_status();
            return;
        }
    }

    // ---- 输入法先挑,它不要的才轮到终端 ----
    // 顺序不能反:输入法没开时 handle_key 立刻返回 false,全键直通;开着时方向键要先
    // 给它翻候选,它不要才当 \033[A 发下去。
    std::string out;
    if(ime.handle_key(key, out)) {
        if(!out.empty()) {
            g_vt->scroll_to_bottom();
            g_pty.write(out);
        }
        return;
    }

    std::string bytes = term::bytes_for(key, g_vt->app_cursor_keys());
    if(bytes.empty()) return;
    g_vt->scroll_to_bottom();
    g_pty.write(bytes);
}

int main() {
    // wcwidth 看的是 LC_CTYPE:不设成 UTF-8 的话汉字一律按 1 格算,双宽字会串格。
    if(!setlocale(LC_CTYPE, env_or("LVGLTERM_LOCALE", "en_US.utf8")) &&
       !setlocale(LC_CTYPE, "C.utf8"))
        setlocale(LC_CTYPE, "en_US.UTF-8");

    linux_console_enter_graphics();
    const int backlight = backlight_current_percent();
    if(backlight > 0) backlight_set_percent(backlight);
    scan_fonts();

    lv_init();
    lv_tick_set_cb(tick_ms);

    const char *fb = env_or("LVGLTERM_FB", "/dev/fb0");
    const int width = env_int("LVGLTERM_WIDTH", LVGLTERM_DEFAULT_WIDTH);
    const int height = env_int("LVGLTERM_HEIGHT", LVGLTERM_DEFAULT_HEIGHT);
    prepare_framebuffer(fb);
    lv_display_t *disp = lv_linux_fbdev_create();
    lv_linux_fbdev_set_file(disp, fb);
    lv_display_set_resolution(disp, width, height);
    if(getenv("LVGLTERM_FB_FORCE_REFRESH")) lv_linux_fbdev_set_force_refresh(disp, true);

    lv_freetype_init(512);

    // ---- 设置 ----
    // 优先级:**默认值 < 配置文件 < 环境变量**(见 term_settings.h)。环境变量压在
    // 最上面是为了保住原来那套 LVGLTERM_FONT* —— 脚本和调试 export 一下就能覆盖。
    term::settings_load(term::settings_path());
    term::TermSettings &st = term::term_settings();
    if(const char *v = getenv("LVGLTERM_FONT"); v && *v) st.font_path = v;
    st.font_size = env_int("LVGLTERM_FONT_SIZE", st.font_size);
    st.ui_font_size = env_int("LVGLTERM_UI_FONT_SIZE", st.ui_font_size);
    // 认不出的 id(比如配置文件里写了个删掉的主题)退回 typix,不会变成没配色。
    term::theme_set_by_id(st.theme_id);

    // ---- 字体 ----
    // 正文先加载:FontManager 的回退链是**第一次 create() 时**按主字体定死的(生僻字
    // 按平面挑、符号字体挑一个),后加载的 UI 字体跟着沾光。
    const int size = st.font_size;
    const int ui_size = ui_size_for(st);

    const std::string font_path = resolve_font_path(st.font_path);
    lv_font_t *font = g_fonts.load(font_path, size);
    if(!font) {
        const std::string fallback = g_fonts.default_font_path();
        fprintf(stderr, "lvglterm: 读不了 %s,退回 %s\n", font_path.c_str(), fallback.c_str());
        if(!fallback.empty() && fallback != font_path) font = g_fonts.load(fallback, size);
    }
    if(!font) {
        fprintf(stderr, "lvglterm: 一个字体都加载不了,~/.fonts 里有 .ttf 吗?\n");
        linux_console_restore();
        return 1;
    }
    // 同一份字体小一号给浮层用。加载失败就跟着正文字号(难看但不至于没有)。
    lv_font_t *ui_font = g_fonts.load(g_fonts.current_path(), ui_size);
    if(!ui_font) ui_font = font;
    g_ui_font = ui_font;
    lv_font_t *bold = load_styled_font(FontStyle::Bold, size);
    lv_font_t *italic = load_styled_font(FontStyle::Italic, size);

    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x000000), 0);
    lv_obj_set_style_pad_all(scr, 0, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    if(!g_ui.create(scr, font, ui_font, 0, 0, width, height)) {
        fprintf(stderr, "lvglterm: %d 号字在 %dx%d 上连一格都放不下\n", size, width, height);
        linux_console_restore();
        return 1;
    }
    g_ui.set_fonts(font, ui_font, bold, italic);
    g_ui.set_cursor_style(st.cursor_style, st.cursor_blink);

    // Vt 的尺寸由格子数决定,所以只能等 UI 建完再建,建好挂过去。
    term::Vt vt(g_ui.cols(), g_ui.rows());
    g_vt = &vt;
    g_ui.attach(&vt);
    vt.set_scrollback_limit((size_t)st.scrollback);
    g_ui.invalidate_all();

    // 设置界面:满屏浮层,建完是收着的(长按 △ 才 show)。建不起来不影响用 ——
    // 那就是没设置界面,终端照跑。
    if(!g_settings_ui.create(scr, ui_font, width, height))
        fprintf(stderr, "lvglterm: 设置界面建不起来,长按 △ 无效\n");
    build_overlays();

    // ---- 起 shell ----
    // ★ 到这一行为止一个线程都没起过(fork 的安全前提,见文件头)。
    std::string shell = shell_path();
    if(shell.empty() || access(shell.c_str(), X_OK) != 0) shell = "/bin/bash";
    if(access(shell.c_str(), X_OK) != 0) shell = "/bin/sh";

    const bool spawned = g_pty.spawn(shell, g_ui.cols(), g_ui.rows(), home_dir(),
                                     "xterm-256color", env_or("LVGLTERM_LOCALE", "en_US.utf8"));

    // ---- 从这里开始才有线程 ----
    input_start_list(env_or("LVGLTERM_INPUTS", LVGLTERM_DEFAULT_EXTRA_INPUTS));
    input_start(env_or("LVGLTERM_INPUT", LVGLTERM_DEFAULT_INPUT));
    if(spawned) typix_ime().begin();

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    if(!spawned) {
        // 起不来也要把界面留在屏上:一片黑屏既不知道为什么,也不知道 ✕ 还用不用得了。
        // 输入线程已经起来了,按 ✕ 就能退。
        g_ui.show_osd("无法启动 " + shell + ",按 ✕ 或 F10 返回启动器", lv_tick_get(), 60000);
    } else {
        g_ui.show_osd("F10 菜单", lv_tick_get(), 2000);
    }
    update_ime_bar();
    update_status();

    while(!g_quit && !g_signal_quit) {
        // 按键先全部取出来按序处理,再干别的 —— 顺序就是按下顺序(见 input.h)。
        for(int key = 0; input_pop_key(key);) app_handle_key(key);

        if(g_pty.valid()) {
            std::string in;
            if(!g_pty.read(in)) {
                // 对端关了 = shell 退出了。不立刻收摊:屏幕上那最后几行(多半就是报错)
                // 得留给用户看,退出的时机交给他自己按 ✕。
                if(!in.empty()) vt.feed(in.data(), in.size());
                g_pty.close();
                g_ui.show_osd("shell 已退出,按 ✕ 或 F10 返回启动器", lv_tick_get(), 60000);
            } else if(!in.empty()) {
                vt.feed(in.data(), in.size());
            }
        }

        std::string reply;
        if(vt.take_reply(reply)) g_pty.write(reply);
        g_pty.flush();

        g_ui.invalidate_dirty();
        vt.clear_dirty();
        // 设置/菜单/帮助盖在上面时这两个浮层看不见,别白算(每圈都要拼签名比内容)。
        if(!g_settings_ui.visible() && !g_menu_visible && !g_help_visible) {
            update_ime_bar();
            update_status();
        }

        const uint32_t now = lv_tick_get();
        g_ui.tick(now);
        voice_overlay::tick(term_voice_style());
        lv_timer_handler();
        usleep(5000);
    }

    g_pty.close();
    // 正常退出走 exec 链:不切回文字控制台,下一个进程(启动器)立刻用同一块显存
    // 画自己的界面,中间那一下白闪很扎眼。
    linux_console_set_handoff(true);
    linux_console_restore();
    return 0;
}
