#include "ui.h"

#include "app.h"
#include "api.h"
#include "cover.h"
#include "typix_ime.h"
#include "font_manager.h"
#include "record.h"
#include "store.h"
#include "theme.h"
#include "util.h"
#include "voice_overlay.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// ── 配色 ─────────────────────────────────────────────────────────────────────

namespace {

// 这些值由 apply_theme() 从系统主题(~/.pjournal-lvgl/settings/theme,见 theme.h)推出来,
// 界面代码只管读它们、不写死颜色。初值就是原来那套深色配色 —— apply_theme() 之前
// 万一有人用到,画出来还是老样子。
uint32_t kColBg = 0x101216;
uint32_t kColText = 0xe6e8ea;
uint32_t kColDim = 0x94a0b0;
uint32_t kColRule = 0x39404e;
uint32_t kColNotice = 0xf0c674;
uint32_t kColAccent = 0x7fd4a0;
uint32_t kColHiBg = 0xc6cfda;
uint32_t kColHiText = 0x0e1116;
uint32_t kColBarBg = 0x1b1f26;
// 「喜欢」那颗心点亮时的红。语义色,不跟主题 —— 换什么皮红心都是红的。
constexpr uint32_t kColLiked = 0xff6b81;

// a、b 都是 0xRRGGBB,t=0 取 a、t=1 取 b。
uint32_t mix(uint32_t a, uint32_t b, float t) {
    auto lerp = [t](uint32_t ca, uint32_t cb) {
        return (uint32_t)((int)(ca & 0xff) + ((int)(cb & 0xff) - (int)(ca & 0xff)) * t + 0.5f);
    };
    return (lerp(a >> 16, b >> 16) << 16) | (lerp((a >> 8) & 0xff, (b >> 8) & 0xff) << 8) |
           lerp(a, b);
}

// 主题只给 bg/fg/muted/accent/heading 五个色,界面缺的那几个从 bg → fg 之间插:
// 分隔线和面板底都只是「比底色稍稍朝正文那头挪一点」,插值比再往表里加字段稳。
void apply_theme() {
    const ThemeDef &t = theme_current();
    kColBg = t.bg;
    kColText = t.fg;
    kColDim = t.muted;
    kColNotice = t.heading;
    kColAccent = t.accent;
    // 选中行整行反色 —— 和启动器选中的格子是同一套规矩。
    kColHiBg = t.fg;
    kColHiText = t.bg;
    kColRule = mix(t.bg, t.fg, 0.22f);
    kColBarBg = mix(t.bg, t.fg, 0.06f);
}

lv_obj_t *g_screen = nullptr;
// 首页那张唱片机图。整片重建时它跟着被删,所以 ui_render 里清完屏得把它置空 ——
// 否则 ui_record_tick 会拿着一块已经析构的对象去 invalidate。
lv_obj_t *g_record_image = nullptr;
int g_font_size = 34;
lv_font_t *g_font = nullptr;
lv_font_t *g_title_font = nullptr;

// 整块屏每次重绘都拆了重建,所以「点哪儿」的命中表也只能每帧重填。放在这里跟着
// 那一帧走,比给每个控件挂回调再反查对象稳 —— 控件随时会被删掉。
struct Hit {
    int x0 = 0;
    int y0 = 0;
    int x1 = 0;
    int y1 = 0;
    bool candidate = false;
    int value = 0;  // 候选:数字键 1..9;行:列表下标
    char key = 0;   // 非 0 时这片点下去等于按了这个键(和 value 二选一)
};
std::vector<Hit> g_hits;

}  // namespace

// ── 文本度量 ─────────────────────────────────────────────────────────────────

// 缩放到当前字号的像素数。所有间距都从这里出去:写死像素的话,把字号一调大,
// 行距还是老的,底部的提示条就会被正文盖住。
static int ui_px(int base) { return (base * g_font_size + 17) / 34; }

static int line_h() { return g_font ? lv_font_get_line_height(g_font) : 0; }

// 封面取图/解码的边长:屏幕能放下的最大正方块。全屏那块视图就是按它 1:1 画的,
// 首页右上角那块(屏宽的三分之一)由 LVGL 从同一张图上缩下去 —— 取一次图两个
// 尺寸都能用,按 f 进全屏是立刻就有的,不用再等一次网络。
int ui_cover_size() {
    const int w = lv_display_get_horizontal_resolution(nullptr);
    const int h = lv_display_get_vertical_resolution(nullptr);
    return w < h ? w : h;
}

static size_t utf8_len(unsigned char lead) {
    if((lead & 0xE0) == 0xC0) return 2;
    if((lead & 0xF0) == 0xE0) return 3;
    if((lead & 0xF8) == 0xF0) return 4;
    return 1;
}

static int text_w(lv_font_t *font, const std::string &text) {
    if(text.empty()) return 0;
    return lv_text_get_width(text.c_str(), (uint32_t)text.size(), font, 0);
}

static std::string trim_end(const std::string &text) {
    size_t end = text.size();
    while(end > 0 && (text[end - 1] == ' ' || text[end - 1] == '\t')) end--;
    return text.substr(0, end);
}

// 一行放不下就从尾巴上按字符删,直到 "…" 能塞进去。Go 版的 fitText 同款。
static std::string fit_text(lv_font_t *font, const std::string &text, int width) {
    if(text_w(font, text) <= width) return text;
    std::string out = text;
    while(!out.empty()) {
        utf8_pop_back(out);
        const std::string candidate = trim_end(out) + "…";
        if(text_w(font, candidate) <= width) return candidate;
    }
    return "";
}

// 按宽度折行。和 Go 版一样按字符断,不做西文分词 —— 歌词和评论里中英混排,
// 分词反而会在长英文单词上留一片空白。
static std::vector<std::string> wrap_text(lv_font_t *font, const std::string &text, int width) {
    std::vector<std::string> lines;
    if(width <= 0) return lines;
    std::string body = text;
    while(!body.empty() && (body.back() == '\n' || body.back() == '\r')) body.pop_back();
    if(body.empty()) {
        lines.push_back("");
        return lines;
    }
    std::string cur;
    int cur_w = 0;
    size_t i = 0;
    while(i < body.size()) {
        if(body[i] == '\n') {  // 评论里的硬换行
            lines.push_back(cur);
            cur.clear();
            cur_w = 0;
            i++;
            continue;
        }
        const size_t len = utf8_len((unsigned char)body[i]);
        const std::string ch = body.substr(i, len);
        const int w = text_w(font, ch);
        if(cur_w + w > width && !cur.empty()) {
            lines.push_back(cur);
            cur.clear();
            cur_w = 0;
        }
        cur += ch;
        cur_w += w;
        i += len;
    }
    lines.push_back(cur);
    return lines;
}

// ── 控件小工具 ───────────────────────────────────────────────────────────────

static lv_obj_t *add_label(lv_obj_t *parent, const std::string &text, int x, int y,
                           lv_font_t *font, uint32_t color) {
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, text.c_str());
    lv_obj_set_style_text_font(label, font, LV_PART_MAIN);
    lv_obj_set_style_text_color(label, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_pos(label, x, y);
    return label;
}

static lv_obj_t *add_rect(lv_obj_t *parent, int x, int y, int w, int h, uint32_t color) {
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_style_bg_color(obj, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_style_border_width(obj, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(obj, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(obj, 0, LV_PART_MAIN);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    return obj;
}

static void add_rule(lv_obj_t *parent, int x, int y, int w) {
    add_rect(parent, x, y, w, 2, kColRule);
}

// 圆头矩形。w == h 时就是个正圆 —— 进度条的轨道/填充和末端那颗圆头都用它。
static lv_obj_t *add_pill(lv_obj_t *parent, int x, int y, int w, int h, uint32_t color) {
    lv_obj_t *obj = add_rect(parent, x, y, w, h, color);
    lv_obj_set_style_radius(obj, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    return obj;
}

// 挂一张程序化生成、尺寸已知的图(首页那颗心)。RGB888 的 dsc 直接当 src 用,
// LVGL 不会拷一份,所以图得一直活着 —— cover_heart 那边是按 (size,color) 缓存的。
static lv_obj_t *add_image(lv_obj_t *parent, const lv_image_dsc_t *dsc, int x, int y, int w,
                           int h) {
    if(dsc == nullptr) return nullptr;
    lv_obj_t *image = lv_image_create(parent);
    lv_image_set_src(image, dsc);
    lv_obj_set_pos(image, x, y);
    lv_obj_set_size(image, w, h);
    lv_obj_set_style_pad_all(image, 0, LV_PART_MAIN);
    lv_image_set_inner_align(image, LV_IMAGE_ALIGN_STRETCH);
    lv_obj_remove_flag(image, LV_OBJ_FLAG_SCROLLABLE);
    return image;
}

// 选中行:先铺一条浅色底,再把字画上去。原版是直接反色(单色屏),这里用
// 「浅底 + 深字」表达同一件事。
static void add_row(lv_obj_t *parent, const std::string &text, int x, int y, int w, int h,
                    bool selected) {
    if(selected) add_rect(parent, x, y, w, h, kColHiBg);
    add_label(parent, text, x + ui_px(8), y, g_font, selected ? kColHiText : kColText);
}

static std::string result_line(const Song &song) {
    if(song.artists.empty()) return song.name;
    return song.name + " - " + song.artists;
}

static std::string integer(int value) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", value);
    return buf;
}

// 把选中项放在可视区中间:和 Go 版的 visibleStart 同一套夹取,只是 bias 取半屏。
static int visible_start(int selected, int count, int visible, int bias) {
    if(count <= visible) return 0;
    int start = selected - bias;
    if(start < 0) return 0;
    const int last = count - visible;
    if(start > last) return last;
    return start;
}

static std::string playback_time(int ms) {
    if(ms < 0) ms = 0;
    const int total = ms / 1000;
    char buf[16];
    snprintf(buf, sizeof(buf), "%02d:%02d", total / 60, total % 60);
    return buf;
}

// ── 布局 ─────────────────────────────────────────────────────────────────────

namespace {

struct Geo {
    int w = 0;
    int h = 0;
    int mx = 0;
    int head_y = 0;
    int head_rule = 0;
    int body_y = 0;
    int foot_rule = 0;
    int foot_y = 0;
    int line_h = 0;
    int row_h = 0;
    int rows = 1;
};

// 整块屏的骨架:顶栏、底栏、正文区。正文能放几行是按字体实际行高算出来的,
// 不是猜的 —— 换字号、换字体都不用改这里。
Geo layout(int extra_bottom) {
    Geo g;
    g.w = lv_display_get_horizontal_resolution(nullptr);
    g.h = lv_display_get_vertical_resolution(nullptr);
    g.mx = ui_px(16);
    g.line_h = lv_font_get_line_height(g_font);
    g.row_h = g.line_h + ui_px(8);
    g.head_y = ui_px(6);
    g.head_rule = g.head_y + lv_font_get_line_height(g_title_font) + ui_px(7);
    g.foot_y = g.h - g.line_h - ui_px(14) - extra_bottom;
    g.foot_rule = g.foot_y - ui_px(8);
    g.body_y = g.head_rule + ui_px(8);
    const int body_h = g.foot_rule - ui_px(6) - g.body_y;
    g.rows = body_h / g.row_h;
    if(g.rows < 1) g.rows = 1;
    return g;
}

}  // namespace

// ── 输入法候选条 ─────────────────────────────────────────────────────────────

static std::string ime_state_text() {
    TypixIme &ime = typix_ime();
    if(!ime.connected()) return "未连接";
    std::string s = ime.active() ? "开" : "关";
    const std::string schema = ime.schema_name();
    if(!schema.empty()) s += " · " + schema;
    if(ime.active()) {
        s += ime.english() ? " · 英" : (ime.fullwidth() ? " · 全" : " · 半");
        if(ime.trad()) s += "繁";
    }
    return s;
}

// 底栏上方那条候选带:编码 + 分隔线 + 候选。只有组字时才占位置,没组字时
// 整条不出现,正文区照旧铺满。
static bool ime_strip_visible() {
    TypixIme &ime = typix_ime();
    if(!ime.active()) return false;
    return !ime.composition().empty() || !ime.candidates().empty();
}

static int ime_strip_height() {
    if(!ime_strip_visible()) return 0;
    // 上下留白 + 编码行 + 间隙 + 候选行
    return ui_px(8) * 2 + line_h() + ui_px(6) + line_h();
}

static void draw_ime_strip(const Geo &geo) {
    TypixIme &ime = typix_ime();
    const int pad = ui_px(10);
    const int h = ime_strip_height();
    // 底栏已经按 ime_strip_height() 往上让过位了(foot_y 里减掉了 h),所以这条带子
    // 接在底栏文字下面就行 —— 直接用 foot_y 往下算,别再从屏底倒推,否则两行会叠上。
    const int y0 = geo.foot_y + geo.line_h + ui_px(6);

    lv_obj_t *bar = add_rect(g_screen, 0, y0, geo.w, h, kColBarBg);
    const int inner = pad;
    add_label(bar, ime.composition(), inner, ui_px(8), g_font, kColAccent);
    add_rule(bar, inner, ui_px(8) + line_h() + ui_px(3), geo.w - inner * 2);

    const auto &cands = ime.candidates();
    const int cy = ui_px(8) + line_h() + ui_px(6);
    int x = inner;
    for(size_t i = 0; i < cands.size(); i++) {
        char buf[8];
        snprintf(buf, sizeof(buf), "%d.", (int)i + 1);
        const std::string item = std::string(buf) + cands[i];
        const bool on = (int)i == ime.highlight_index();
        if(on) add_rect(bar, x - ui_px(4), cy - ui_px(2), text_w(g_font, item) + ui_px(8),
                        line_h() + ui_px(4), kColAccent);
        add_label(bar, item, x, cy, g_font, on ? kColHiText : kColText);
        g_hits.push_back({x - ui_px(4), y0 + cy - ui_px(2), x + text_w(g_font, item) + ui_px(4),
                          y0 + cy + line_h() + ui_px(4), true, (int)i + 1});
        x += text_w(g_font, item) + ui_px(26);
    }
}

// ── 顶栏 / 底栏 ──────────────────────────────────────────────────────────────

static std::string header_status(const AppState &state) {
    std::string status = ime_state_text() + " V" + integer(state.volume);
    if(state.has_battery) status += " B" + integer(state.battery);
    if(!state.online) status = "离线 " + status;
    return status;
}

static const char *mode_label(ViewMode mode) {
    switch(mode) {
    case ViewMode::Search: return "搜索";
    case ViewMode::PlaylistSearch: return "搜歌单";
    case ViewMode::Login: return "登录";
    case ViewMode::HotSearch: return "热搜";
    case ViewMode::Menu: return "菜单";
    case ViewMode::UserPlaylists: return "歌单";
    case ViewMode::PlaylistSongs: return "歌曲";
    case ViewMode::DailySongs: return "日推";
    case ViewMode::RecommendPlaylists: return "推荐";
    case ViewMode::Comments:
    case ViewMode::CommentDetail: return "评论";
    case ViewMode::Lyrics: return "歌词";
    case ViewMode::Playlist: return "列表";
    case ViewMode::LocalMusic: return "本地";
    case ViewMode::Settings: return "设置";
    case ViewMode::DownloadQueue: return "下载";
    case ViewMode::Help: return "帮助";
    case ViewMode::SimiSong: return "相似";
    case ViewMode::Heartbeat: return "心动";
    case ViewMode::PersonalFm: return "FM";
    default: return "播放";
    }
}

static void draw_header(const AppState &state, const Geo &geo) {
    add_label(g_screen, "网易云", geo.mx, geo.head_y, g_title_font, kColText);
    const int label_x = geo.mx + text_w(g_title_font, "网易云") + ui_px(14);
    add_label(g_screen, mode_label(state.mode), label_x, geo.head_y, g_title_font, kColDim);

    // 右侧状态串从右边往左排,和 modeLabel 之间留出 label_x 之后的一半屏宽。
    const int right = geo.w - geo.mx;
    const int avail = right - label_x - ui_px(20);
    const std::string status = fit_text(g_font, header_status(state), avail);
    add_label(g_screen, status, right - text_w(g_font, status), geo.head_y + ui_px(4), g_font,
              kColDim);
    add_rule(g_screen, geo.mx, geo.head_rule, geo.w - geo.mx * 2);
}

static void draw_overlay(const Geo &geo, const std::string &label, int value) {
    const int w = ui_px(220);
    const int h = ui_px(52);
    const int x = (geo.w - w) / 2;
    const int y = (geo.h - h) / 2;
    add_rect(g_screen, x, y, w, h, kColBarBg);
    add_rect(g_screen, x, y, w, 2, kColAccent);
    add_rect(g_screen, x, y + h - 2, w, 2, kColAccent);
    add_label(g_screen, label, x + ui_px(12), y + ui_px(6), g_font, kColText);
    const int bar_x = x + ui_px(12);
    const int bar_w = w - ui_px(24);
    const int bar_y = y + h - ui_px(18);
    add_rect(g_screen, bar_x, bar_y, bar_w, ui_px(8), kColRule);
    if(value > 0) {
        int fill = bar_w * value / 100;
        if(fill < ui_px(4)) fill = ui_px(4);
        add_rect(g_screen, bar_x, bar_y, fill, ui_px(8), kColAccent);
    }
}

static void draw_footer(const AppState &state, const Geo &geo, const std::string &fallback) {
    add_rule(g_screen, geo.mx, geo.foot_rule, geo.w - geo.mx * 2);
    // 提示条只有一句位置:有事发生就先报事,没事但在等网络就报「缓冲中...」,两个
    // 都没有才轮到各视图自己的键位提示。
    std::string text = fallback;
    bool emphasize = false;
    if(!state.notice.empty()) {
        text = state.notice;
        emphasize = true;
    } else if(state.buffering) {
        text = "缓冲中...";
        emphasize = true;
    }
    add_label(g_screen, fit_text(g_font, text, geo.w - geo.mx * 2), geo.mx, geo.foot_y, g_font,
              emphasize ? kColNotice : kColDim);

    const uint32_t now = app_now_ms();
    if(state.volume_until_ms > now) draw_overlay(geo, "音量 " + integer(state.volume) + "%", state.volume);
}

// ── 各视图 ───────────────────────────────────────────────────────────────────

// 首页底部的键位提示。信息面板默认展开,这一条是键盘用户唯一能发现 i 的地方。
static const char *const kHomeHint =
    "M菜单 /搜索 i信息 l喜欢 r相似 f封面 ↑歌词 ↓列表 Q退出";

// 首页那颗心亮不亮。表没取回来(没登录/离线/接口挂了)时一律当没喜欢。
static bool song_liked(const AppState &state, int64_t id) {
    if(!state.liked_known || id == 0) return false;
    for(int64_t value : state.liked_ids)
        if(value == id) return true;
    return false;
}

// 首页 = 「正在播放」:正中一台唱片机,盘心那块圆片是转着的封面。播放状态不写成字,
// 由机器自己演:在播时盘转、唱针落在盘上;暂停时针不动、针还在盘上;没在放针抬到
// 盘外,盘心露出唱片自己的圆标。
//
// 歌名/歌手/进度默认常驻 —— 上划或按 i 可以把它收起来,把整块正文区让给唱盘
// (屏幕越大盘越大),唱盘跟着放大下移。收起来的状态跟人走,不随切歌复位。
static void draw_home(const AppState &state, const Geo &geo) {
    // current_song 正常总是跟着 current 走;万一它空着(队列还在、这首还没取到),
    // 退回队列里那一首,免得首页一片空白。
    const Song &loaded = state.current_song;
    const Song *queued = nullptr;
    if(loaded.id == 0 && loaded.path.empty() && state.current >= 0 &&
       state.current < (int)state.queue.size())
        queued = &state.queue[state.current];
    const Song &song = queued != nullptr ? *queued : loaded;
    const bool have = song.id != 0 || !song.path.empty();

    // 三行的位置先定死,面板收起时那块地方也归唱盘 —— 机器的尺寸只由「还剩多少
    // 地方」决定,行高随字号变也不会挤到它。
    const bool show_info = state.info_open || !have;
    const int title_h = lv_font_get_line_height(g_title_font);
    const int gap_a = ui_px(6);
    const int gap_b = ui_px(20);
    const int info_h = title_h + gap_a + geo.line_h + gap_b + geo.line_h;
    const int info_bottom = geo.foot_rule - ui_px(10);
    const int info_top = info_bottom - info_h;
    const int line1_y = info_top;
    const int line2_y = line1_y + title_h + gap_a;
    const int line3_y = line2_y + geo.line_h + gap_b;
    const int avail = geo.w - geo.mx * 2;

    const int record_bottom = show_info ? info_top - ui_px(14) : geo.foot_rule - ui_px(10);
    record_layout(geo.mx, geo.body_y, avail, record_bottom - geo.body_y);
    g_record_image =
        add_image(g_screen, record_image(), record_image_x(), record_image_y(),
                  record_image_w(), record_image_h());

    if(!have) {
        add_label(g_screen, "未在播放", geo.mx, line1_y, g_title_font, kColDim);
        add_label(g_screen, state.logged_in ? "M 菜单 · / 搜索"
                                            : "M 菜单 · / 搜索,登录后可看歌单",
                  geo.mx, line2_y, g_font, kColDim);
        draw_footer(state, geo, "M菜单 /搜索 H帮助 Q退出");
        return;
    }

    if(!show_info) {
        draw_footer(state, geo, kHomeHint);
        return;
    }

    // 第一行:歌名靠左,那颗心摆在行的右端 —— 和封面一样,一眼就看得出这首喜不
    // 喜欢,点它等于按 l。
    const int heart_px = geo.line_h;
    const std::string title = fit_text(g_title_font, song.name, avail - heart_px - ui_px(16));
    add_label(g_screen, title, geo.mx, line1_y, g_title_font, kColText);

    const int heart_x = geo.w - geo.mx - heart_px;
    const int heart_y = line1_y + (title_h - heart_px) / 2;
    const bool liked = song_liked(state, song.id);
    add_image(g_screen, cover_heart(heart_px, liked ? kColLiked : kColDim, kColBg), heart_x,
              heart_y, heart_px, heart_px);
    g_hits.push_back({heart_x, heart_y, heart_x + heart_px, heart_y + heart_px, false, 0, 'l'});

    std::string sub = song.artists;
    if(!song.album.empty()) sub += (sub.empty() ? "" : " · ") + song.album;
    if(sub.empty()) sub = song.local ? "本地音乐" : "未知专辑";
    add_label(g_screen, sub, geo.mx, line2_y, g_font, kColDim);

    // 第三行:左时间 + 进度条 + 右时间。进度条两头各留一个时间的宽度,中间那条
    // 才是可变的 —— 这样时间读数变宽变窄,条子本身不会跟着抖。
    const int duration = state.duration_ms > 0 ? state.duration_ms : song.duration_ms;
    const int time_px = text_w(g_font, "00:00");
    const int inset = ui_px(14);
    const int bar_x = geo.mx + time_px + inset;
    const int bar_w = avail - (time_px + inset) * 2;
    const int bar_h = ui_px(6);
    const int bar_y = line3_y + (geo.line_h - bar_h) / 2;

    add_label(g_screen, playback_time(state.position_ms), geo.mx, line3_y, g_font, kColText);
    const std::string total = playback_time(duration);
    add_label(g_screen, total, geo.w - geo.mx - text_w(g_font, total), line3_y, g_font, kColDim);

    if(bar_w > bar_h) {
        add_pill(g_screen, bar_x, bar_y, bar_w, bar_h, kColBarBg);
        int position = state.position_ms;
        if(position < 0) position = 0;
        if(duration > 0 && position > duration) position = duration;
        const int knob = ui_px(13);
        const int fill = duration > 0 ? bar_w * position / duration : 0;
        if(fill > 0) add_pill(g_screen, bar_x, bar_y, fill < bar_h ? bar_h : fill, bar_h, kColAccent);
        // 圆头跟着填充的末端走;还没开始时也留一颗在起点,进度一眼看得见。
        int knob_x = bar_x + fill - knob / 2;
        if(knob_x < bar_x) knob_x = bar_x;
        if(knob_x > bar_x + bar_w - knob) knob_x = bar_x + bar_w - knob;
        add_pill(g_screen, knob_x, bar_y + bar_h / 2 - knob / 2, knob, knob, kColAccent);
    }

    draw_footer(state, geo, kHomeHint);
}

static void draw_menu(const AppState &state, const Geo &geo) {
    const std::string account = state.logged_in ? state.profile.nickname : "未登录";
    add_label(g_screen, "账号: " + fit_text(g_font, account, geo.w - geo.mx * 2 - ui_px(80)),
              geo.mx, geo.body_y, g_font, kColDim);

    const int top = geo.body_y + geo.row_h;
    const int row_h = geo.row_h + ui_px(4);
    const int visible = (geo.foot_rule - ui_px(6) - top) / row_h;
    const int start = visible_start(state.menu_selected, kMenuCount, visible, visible / 2);
    for(int row = 0; row < visible; row++) {
        const int index = start + row;
        if(index >= kMenuCount) break;
        std::string text = kMenuItems[index];
        switch(index) {
        case 2:
            if(!state.playlists.empty()) text += " " + integer((int)state.playlists.size());
            break;
        case 3:
            if(!state.daily_songs.empty()) text += " " + integer((int)state.daily_songs.size());
            break;
        case 4:
            if(!state.recommend_playlists.empty())
                text += " " + integer((int)state.recommend_playlists.size());
            break;
        case 9: {
            int outstanding = 0;
            for(const DownloadTask &task : state.downloads)
                if(task.state != DownloadState::Done) outstanding++;
            if(outstanding > 0) text += " " + integer(outstanding);
            break;
        }
        default: break;
        }
        const int y = top + row * row_h;
        add_row(g_screen, fit_text(g_font, text, geo.w - geo.mx * 2), geo.mx, y,
                geo.w - geo.mx * 2, geo.row_h, index == state.menu_selected);
        g_hits.push_back({geo.mx, y, geo.w - geo.mx, y + geo.row_h, false, index});
    }
    draw_footer(state, geo, "摇杆↑↓选择  OK进入  Back返回");
}

static void draw_login(const AppState &state, const Geo &geo) {
    std::string phone = state.login_phone.empty() ? "手机号" : state.login_phone;
    std::string captcha = state.login_captcha.empty() ? "短信验证码" : state.login_captcha;
    if(typix_ime().active() && state.login_field == 0 && !typix_ime().composition().empty())
        phone += " " + typix_ime().composition();
    if(typix_ime().active() && state.login_field == 1 && !typix_ime().composition().empty())
        captcha += " " + typix_ime().composition();

    const std::string rows[2] = {"手机: " + phone, "验证码: " + captcha};
    const int row_h = geo.row_h + ui_px(6);
    for(int row = 0; row < 2; row++) {
        const int y = geo.body_y + row * row_h;
        add_row(g_screen, fit_text(g_font, rows[row], geo.w - geo.mx * 2 - ui_px(16)), geo.mx, y,
                geo.w - geo.mx * 2, geo.row_h, row == state.login_field);
        g_hits.push_back({geo.mx, y, geo.w - geo.mx, y + geo.row_h, false, row});
    }
    const int hint_y = geo.body_y + row_h * 2 + ui_px(12);
    std::string hint = "↑↓切换  S发验证码  Enter登录  Back返回";
    if(state.sms_until_ms > app_now_ms()) {
        const int left = (int)((state.sms_until_ms - app_now_ms()) / 1000) + 1;
        hint = "验证码已发送, " + integer(left) + " 秒后可重发";
    }
    add_label(g_screen, fit_text(g_font, hint, geo.w - geo.mx * 2), geo.mx, hint_y, g_font, kColDim);
    draw_footer(state, geo, "输入法 Ctrl+Space 切换");
}

static void draw_search(const AppState &state, const Geo &geo) {
    const int box_h = geo.line_h + ui_px(16);
    add_rect(g_screen, geo.mx, geo.body_y, geo.w - geo.mx * 2, box_h, kColBarBg);
    std::string query = state.query;
    if(typix_ime().active() && !typix_ime().composition().empty())
        query += " " + typix_ime().composition();
    add_label(g_screen, fit_text(g_font, query, geo.w - geo.mx * 2 - ui_px(20)),
              geo.mx + ui_px(10), geo.body_y + ui_px(8), g_font, kColText);

    const int top = geo.body_y + box_h + ui_px(10);
    const int visible = (geo.foot_rule - ui_px(6) - top) / geo.row_h;
    const int start = visible_start(state.selected, (int)state.results.size(), visible, visible / 2);
    for(int row = 0; row < visible; row++) {
        const int index = start + row;
        if(index < 0 || index >= (int)state.results.size()) continue;
        const int y = top + row * geo.row_h;
        add_row(g_screen, fit_text(g_font, result_line(state.results[index]),
                                  geo.w - geo.mx * 2 - ui_px(16)),
                geo.mx, y, geo.w - geo.mx * 2, geo.row_h, index == state.selected);
        g_hits.push_back({geo.mx, y, geo.w - geo.mx, y + geo.row_h, false, index});
    }
    if(state.results.empty())
        add_label(g_screen, "输入关键词后按 Enter 搜索", geo.mx, top, g_font, kColDim);
    draw_footer(state, geo, "Enter搜索  ↑↓选歌  A加入 P播放 D下载 C评论");
}

static void draw_playlist_search(const AppState &state, const Geo &geo) {
    const int box_h = geo.line_h + ui_px(16);
    add_rect(g_screen, geo.mx, geo.body_y, geo.w - geo.mx * 2, box_h, kColBarBg);
    if(!state.playlist_search_list_focus)
        add_rect(g_screen, geo.mx, geo.body_y + box_h - ui_px(3), geo.w - geo.mx * 2, ui_px(3),
                 kColAccent);
    std::string query = state.query;
    if(typix_ime().active() && !typix_ime().composition().empty())
        query += " " + typix_ime().composition();
    add_label(g_screen, fit_text(g_font, query, geo.w - geo.mx * 2 - ui_px(20)),
              geo.mx + ui_px(10), geo.body_y + ui_px(8), g_font, kColText);

    const int top = geo.body_y + box_h + ui_px(10);
    const int visible = (geo.foot_rule - ui_px(6) - top) / geo.row_h;
    const int count = (int)state.playlist_search_results.size();
    const int start = visible_start(state.selected, count, visible, visible / 2);
    for(int row = 0; row < visible; row++) {
        const int index = start + row;
        if(index < 0 || index >= count) continue;
        const Playlist &playlist = state.playlist_search_results[index];
        std::string text = playlist.name;
        if(playlist.track_count > 0) text += " (" + integer(playlist.track_count) + ")";
        const int y = top + row * geo.row_h;
        add_row(g_screen, fit_text(g_font, text, geo.w - geo.mx * 2 - ui_px(16)), geo.mx, y,
                geo.w - geo.mx * 2, geo.row_h,
                index == state.selected && state.playlist_search_list_focus);
        g_hits.push_back({geo.mx, y, geo.w - geo.mx, y + geo.row_h, false, index});
    }
    if(state.playlist_search_results.empty())
        add_label(g_screen, "输入关键词后按 Enter 搜索歌单", geo.mx, top, g_font, kColDim);
    draw_footer(state, geo, state.playlist_search_list_focus
                                 ? "Enter打开  ↑↓选择  Back返回搜索"
                                 : "Enter搜索  ↑↓选择歌单  Back返回");
}

static void draw_hot_search(const AppState &state, const Geo &geo) {
    if(state.hot_keywords.empty()) {
        add_label(g_screen, "暂无热搜", geo.mx, geo.body_y, g_font, kColDim);
        draw_footer(state, geo, "Back返回");
        return;
    }
    const int visible = geo.rows;
    const int start = visible_start(state.selected, (int)state.hot_keywords.size(), visible,
                                    visible / 2);
    for(int row = 0; row < visible; row++) {
        const int index = start + row;
        if(index < 0 || index >= (int)state.hot_keywords.size()) continue;
        const int y = geo.body_y + row * geo.row_h;
        const std::string text = integer(index + 1) + ". " + state.hot_keywords[index];
        add_row(g_screen, fit_text(g_font, text, geo.w - geo.mx * 2 - ui_px(16)), geo.mx, y,
                geo.w - geo.mx * 2, geo.row_h, index == state.selected);
        g_hits.push_back({geo.mx, y, geo.w - geo.mx, y + geo.row_h, false, index});
    }
    draw_footer(state, geo, "OK搜索热词  Back返回");
}

static void draw_playlists(const AppState &state, const Geo &geo,
                           const std::vector<Playlist> &items, const std::string &title,
                           const std::string &empty_hint) {
    if(items.empty()) {
        add_label(g_screen, empty_hint, geo.mx, geo.body_y, g_font, kColDim);
        draw_footer(state, geo, "Back返回");
        return;
    }
    add_label(g_screen, fit_text(g_font, title, geo.w - geo.mx * 2), geo.mx, geo.body_y, g_font,
              kColDim);
    const int top = geo.body_y + geo.row_h;
    const int visible = (geo.foot_rule - ui_px(6) - top) / geo.row_h;
    const int start = visible_start(state.selected, (int)items.size(), visible, visible / 2);
    for(int row = 0; row < visible; row++) {
        const int index = start + row;
        if(index < 0 || index >= (int)items.size()) continue;
        std::string text = items[index].name;
        if(items[index].track_count > 0) text += " (" + integer(items[index].track_count) + ")";
        const int y = top + row * geo.row_h;
        add_row(g_screen, fit_text(g_font, text, geo.w - geo.mx * 2 - ui_px(16)), geo.mx, y,
                geo.w - geo.mx * 2, geo.row_h, index == state.selected);
        g_hits.push_back({geo.mx, y, geo.w - geo.mx, y + geo.row_h, false, index});
    }
    draw_footer(state, geo, "OK打开 A加入 P播放 C评论");
}

static void draw_song_list(const AppState &state, const Geo &geo, const std::vector<Song> &songs,
                           const std::string &title, const std::string &empty_hint) {
    if(!title.empty())
        add_label(g_screen, fit_text(g_font, title, geo.w - geo.mx * 2), geo.mx, geo.body_y, g_font,
                  kColDim);
    const int top = title.empty() ? geo.body_y : geo.body_y + geo.row_h;
    if(songs.empty()) {
        add_label(g_screen, empty_hint, geo.mx, top, g_font, kColDim);
        draw_footer(state, geo, "Back返回");
        return;
    }
    const int visible = (geo.foot_rule - ui_px(6) - top) / geo.row_h;
    const int start = visible_start(state.selected, (int)songs.size(), visible, visible / 2);
    for(int row = 0; row < visible; row++) {
        const int index = start + row;
        if(index < 0 || index >= (int)songs.size()) continue;
        const int y = top + row * geo.row_h;
        add_row(g_screen, fit_text(g_font, result_line(songs[index]), geo.w - geo.mx * 2 - ui_px(16)),
                geo.mx, y, geo.w - geo.mx * 2, geo.row_h, index == state.selected);
        g_hits.push_back({geo.mx, y, geo.w - geo.mx, y + geo.row_h, false, index});
    }
    draw_footer(state, geo, "A加入 P播放歌单 Enter单曲 D下载 C评论");
}

static void draw_comments(const AppState &state, const Geo &geo) {
    const std::string title =
        state.active_comment_title.empty() ? "评论" : state.active_comment_title;
    add_label(g_screen, fit_text(g_font, title, geo.w - geo.mx * 2), geo.mx, geo.body_y, g_font,
              kColDim);
    const int top = geo.body_y + geo.row_h;
    if(state.comments.empty()) {
        add_label(g_screen, "暂无评论", geo.mx, top, g_font, kColDim);
        draw_footer(state, geo, "Back返回");
        return;
    }
    const int visible = (geo.foot_rule - ui_px(6) - top) / geo.row_h;
    const int start = visible_start(state.selected, (int)state.comments.size(), visible, visible / 2);
    for(int row = 0; row < visible; row++) {
        const int index = start + row;
        if(index < 0 || index >= (int)state.comments.size()) continue;
        const SongComment &comment = state.comments[index];
        std::string text = comment.user + ": " + comment.content;
        for(char &c : text)
            if(c == '\n' || c == '\r') c = ' ';
        if(comment.liked_count > 0) text += " +" + integer(comment.liked_count);
        const int y = top + row * geo.row_h;
        add_row(g_screen, fit_text(g_font, text, geo.w - geo.mx * 2 - ui_px(16)), geo.mx, y,
                geo.w - geo.mx * 2, geo.row_h, index == state.selected);
        g_hits.push_back({geo.mx, y, geo.w - geo.mx, y + geo.row_h, false, index});
    }
    draw_footer(state, geo, "↑↓浏览  OK详情  Back返回");
}

static void draw_comment_detail(const AppState &state, const Geo &geo) {
    if(state.selected < 0 || state.selected >= (int)state.comments.size()) {
        add_label(g_screen, "评论不存在", geo.mx, geo.body_y, g_font, kColDim);
        draw_footer(state, geo, "Back返回");
        return;
    }
    const SongComment &comment = state.comments[state.selected];
    const std::string title =
        state.active_comment_title.empty() ? "评论" : state.active_comment_title;
    add_label(g_screen, fit_text(g_font, title, geo.w - geo.mx * 2), geo.mx, geo.body_y, g_font,
              kColDim);

    const int rule_y = geo.body_y + geo.row_h;
    add_rule(g_screen, geo.mx, rule_y, geo.w - geo.mx * 2);

    const int head_y = rule_y + ui_px(10);
    std::string head = comment.user;
    if(comment.liked_count > 0) head += "  +" + integer(comment.liked_count);
    int head_w = geo.w - geo.mx * 2;
    if(comment.time_ms > 0) {
        // 时间戳右对齐,作者名让出它占的宽度。
        const std::string stamp = format_time_ms(comment.time_ms);
        add_label(g_screen, stamp, geo.w - geo.mx - text_w(g_font, stamp), head_y, g_font, kColDim);
        head_w -= text_w(g_font, stamp) + ui_px(16);
    }
    add_label(g_screen, fit_text(g_font, head, head_w), geo.mx, head_y, g_font, kColText);

    const int body_y = head_y + geo.row_h;
    const int body_w = geo.w - geo.mx * 2;
    const std::vector<std::string> lines = wrap_text(g_font, comment.content, body_w);
    const int max_rows = (geo.foot_rule - ui_px(8) - body_y) / geo.line_h;
    int max_scroll = (int)lines.size() - max_rows;
    if(max_scroll < 0) max_scroll = 0;
    int scroll = state.comment_scroll;
    if(scroll > max_scroll) scroll = max_scroll;
    if(scroll < 0) scroll = 0;
    for(int row = 0; row < max_rows; row++) {
        const int index = scroll + row;
        if(index >= (int)lines.size()) break;
        add_label(g_screen, lines[index], geo.mx, body_y + row * geo.line_h, g_font, kColText);
    }
    draw_footer(state, geo, max_scroll > 0 ? "↑↓滚动  Back返回" : "Back返回");
}

static void draw_lyrics(const AppState &state, const Geo &geo) {
    if(!state.current_song.name.empty())
        add_label(g_screen, fit_text(g_font, state.current_song.name, geo.w - geo.mx * 2), geo.mx,
                  geo.body_y, g_font, kColDim);
    const int top = geo.body_y + geo.row_h;
    if(state.lyrics.empty()) {
        add_label(g_screen, "暂无歌词", geo.mx, top, g_font, kColDim);
        draw_footer(state, geo, "Back返回");
        return;
    }
    const int active = active_lyric_index(state.lyrics, state.position_ms);
    // 高亮行跟着播放走;用户上下一翻就改用翻页位置,直到高亮行真的变了。
    int start = active - 2;
    if(state.lyric_offset != active) start = state.lyric_offset - 2;
    if(start < 0) start = 0;
    const int visible = (geo.foot_rule - ui_px(6) - top) / geo.row_h;
    for(int row = 0; row < visible; row++) {
        const int index = start + row;
        if(index >= (int)state.lyrics.size()) break;
        const int y = top + row * geo.row_h;
        add_row(g_screen, fit_text(g_font, state.lyrics[index].text, geo.w - geo.mx * 2 - ui_px(16)),
                geo.mx, y, geo.w - geo.mx * 2, geo.row_h, index == active);
    }
    draw_footer(state, geo, "摇杆↑↓浏览  OK暂停  Back返回");
}

static void draw_queue(const AppState &state, const Geo &geo) {
    if(state.queue.empty()) {
        add_label(g_screen, "播放列表为空", geo.mx, geo.body_y, g_font, kColDim);
        draw_footer(state, geo, "/ 搜索添加歌曲");
        return;
    }
    const int visible = geo.rows;
    const int start = visible_start(state.selected, (int)state.queue.size(), visible, visible / 2);
    for(int row = 0; row < visible; row++) {
        const int index = start + row;
        if(index < 0 || index >= (int)state.queue.size()) continue;
        std::string text = (index == state.current ? "> " : "  ") + result_line(state.queue[index]);
        const int y = geo.body_y + row * geo.row_h;
        add_row(g_screen, fit_text(g_font, text, geo.w - geo.mx * 2 - ui_px(16)), geo.mx, y,
                geo.w - geo.mx * 2, geo.row_h, index == state.selected);
        g_hits.push_back({geo.mx, y, geo.w - geo.mx, y + geo.row_h, false, index});
    }
    draw_footer(state, geo, "P/OK播放  D移除  C清空");
}

static std::string download_marker(DownloadState state) {
    switch(state) {
    case DownloadState::Active: return "> ";
    case DownloadState::Done: return "+ ";
    case DownloadState::Failed: return "x ";
    default: return "  ";
    }
}

static void draw_download_queue(const AppState &state, const Geo &geo) {
    if(state.downloads.empty()) {
        add_label(g_screen, "下载队列为空", geo.mx, geo.body_y, g_font, kColDim);
        draw_footer(state, geo, "/ 搜索后按 D 加入下载");
        return;
    }
    int active = 0;
    int failed = 0;
    int done = 0;
    for(const DownloadTask &task : state.downloads) {
        switch(task.state) {
        case DownloadState::Active: active++; break;
        case DownloadState::Failed: failed++; break;
        case DownloadState::Done: done++; break;
        default: break;
        }
    }
    std::string summary = "共 " + integer((int)state.downloads.size()) + " 首";
    if(active > 0) summary += " 下载中 " + integer(active);
    if(failed > 0) summary += " 失败 " + integer(failed);
    if(done > 0) summary += " 完成 " + integer(done);
    add_label(g_screen, fit_text(g_font, summary, geo.w - geo.mx * 2), geo.mx, geo.body_y, g_font,
              kColDim);

    const int top = geo.body_y + geo.row_h;
    const int visible = (geo.foot_rule - ui_px(6) - top) / geo.row_h;
    const int start = visible_start(state.selected, (int)state.downloads.size(), visible, visible / 2);
    for(int row = 0; row < visible; row++) {
        const int index = start + row;
        if(index < 0 || index >= (int)state.downloads.size()) continue;
        const DownloadTask &task = state.downloads[index];
        const std::string text = download_marker(task.state) + result_line(task.song);
        const int y = top + row * geo.row_h;
        add_row(g_screen, fit_text(g_font, text, geo.w - geo.mx * 2 - ui_px(16)), geo.mx, y,
                geo.w - geo.mx * 2, geo.row_h, index == state.selected);
        g_hits.push_back({geo.mx, y, geo.w - geo.mx, y + geo.row_h, false, index});
    }
    draw_footer(state, geo, "OK重试  D移除  C清空");
}

static void draw_local_music(const AppState &state, const Geo &geo) {
    draw_song_list(state, geo, state.local_songs, "", "本地音乐为空");
}

// 私人FM:这条流是 app.cpp 自己攒的,不在 state.queue 里,所以不能走 draw_song_list
// —— 当前放的那首得按 fm_index 标出来,和「列表光标」是两回事。
static void draw_personal_fm(const AppState &state, const Geo &geo) {
    const std::string title =
        state.fm_loading ? "私人FM · 正在续下一批..." : "私人FM · 猜你喜欢";
    add_label(g_screen, fit_text(g_font, title, geo.w - geo.mx * 2), geo.mx, geo.body_y, g_font,
              kColDim);
    const int top = geo.body_y + geo.row_h;
    if(state.fm_songs.empty()) {
        add_label(g_screen, state.fm_loading ? "稍等..." : "暂无推荐", geo.mx, top, g_font,
                  kColDim);
        draw_footer(state, geo, "Back返回");
        return;
    }
    const int visible = (geo.foot_rule - ui_px(6) - top) / geo.row_h;
    const int start =
        visible_start(state.selected, (int)state.fm_songs.size(), visible, visible / 2);
    for(int row = 0; row < visible; row++) {
        const int index = start + row;
        if(index < 0 || index >= (int)state.fm_songs.size()) continue;
        const std::string text =
            (index == state.fm_index ? "> " : "  ") + result_line(state.fm_songs[index]);
        const int y = top + row * geo.row_h;
        add_row(g_screen, fit_text(g_font, text, geo.w - geo.mx * 2 - ui_px(16)), geo.mx, y,
                geo.w - geo.mx * 2, geo.row_h, index == state.selected);
        g_hits.push_back({geo.mx, y, geo.w - geo.mx, y + geo.row_h, false, index});
    }
    draw_footer(state, geo, "n下一首  s加入列表  OK选播  Back返回");
}

static void draw_settings(const AppState &state, const Geo &geo) {
    // 主题那一行的值在 app.cpp 里切 —— 切完写的是共享设置,启动器和别的 app
    // 跟着一起变,所以这儿只负责显示当前是第几套。
    const std::string rows[5] = {
        std::string("音质: ") + kQualityOptions[state.quality_index].label,
        std::string("EQ: ") + kEqOptions[state.eq_index].label,
        "字号: " + integer(state.font_size),
        "清理下载缓存",
        std::string("主题: ") + theme_current().label,
    };
    const int row_h = geo.row_h + ui_px(4);
    for(int row = 0; row < 5; row++) {
        const int y = geo.body_y + row * row_h;
        add_row(g_screen, fit_text(g_font, rows[row], geo.w - geo.mx * 2 - ui_px(16)), geo.mx, y,
                geo.w - geo.mx * 2, geo.row_h, row == state.settings_selected);
        g_hits.push_back({geo.mx, y, geo.w - geo.mx, y + geo.row_h, false, row});
    }
    draw_footer(state, geo, "←→切换/增减  OK执行  Back返回");
}

// 帮助页最后一行——照 Go 版的 uiRevision,用于一眼确认板上跑的是哪版。
constexpr const char *kUiRevision = "netease-lvgl r3";

static void draw_help(const Geo &geo) {
    const char *lines[] = {
        "A加入  P/OK播放  D下载队列",
        "列表: D移除  C清空",
        "M菜单  /搜索  ↑歌词  C评论",
        "l喜欢/取消喜欢当前歌曲",
        "r相似歌曲(当前歌)",
        "菜单11猜你喜欢(FM) 12心动 13相似",
        "f封面  Q/Back 主界面退出",
        "Ctrl+Space 输入法  -/= ◯/⬠ 音量",
        "H/? 帮助",
        kUiRevision,
    };
    int y = geo.body_y;
    for(const char *line : lines) {
        add_label(g_screen, line, geo.mx, y, g_font, kColText);
        y += geo.row_h;
    }
    add_label(g_screen, "Esc/OK 返回", geo.mx, geo.foot_y, g_font, kColDim);
}

// 全屏封面:整块屏只画那张方图,顶栏底栏都不画 —— 按屏高铺满,左右露出的
// 是屏幕底色。
static void draw_cover(const Geo &geo) {
    const int side = ui_cover_size();
    const lv_image_dsc_t *art = cover_current();
    if(art == nullptr) art = cover_placeholder(side);
    if(art == nullptr) return;
    lv_obj_t *image = lv_image_create(g_screen);
    lv_image_set_src(image, art);
    lv_obj_set_pos(image, (geo.w - side) / 2, (geo.h - side) / 2);
    lv_obj_set_size(image, side, side);
    lv_image_set_inner_align(image, LV_IMAGE_ALIGN_STRETCH);
    lv_obj_remove_flag(image, LV_OBJ_FLAG_SCROLLABLE);
}

// ── 入口 ─────────────────────────────────────────────────────────────────────

void ui_init() {
    g_screen = lv_screen_active();
    lv_obj_remove_flag(g_screen, LV_OBJ_FLAG_SCROLLABLE);
    ui_theme_reload();
}

void ui_theme_reload() {
    apply_theme();
    record_set_palette(kColBg, kColAccent);
    if(g_screen != nullptr) {
        lv_obj_set_style_bg_color(g_screen, lv_color_hex(kColBg), LV_PART_MAIN);
        lv_obj_set_style_text_color(g_screen, lv_color_hex(kColText), LV_PART_MAIN);
    }
}

// ── 小智语音浮层 ─────────────────────────────────────────────────────────────
//
// 挂 g_screen 上。ui_render 每次整片重建都 lv_obj_clean(g_screen),浮层会跟着被清
// 掉 —— 所以那边画完要 sync 一次当场画回来(见 ui_render),不能只靠 150ms 轮询,
// 否则每按一个键浮层就闪一下。
//
// 下沿钉在底栏的横线之上:底栏(和它上面那条输入法候选带)是常驻的,浮层压上去会
// 把时间和进度条盖掉。
static voice_overlay::Style nea_voice_style() {
    voice_overlay::Style st;
    st.root = g_screen;
    st.font = g_font;
    st.bg = lv_color_hex(kColBg);
    st.fg = lv_color_hex(kColText);
    st.muted = lv_color_hex(kColDim);
    st.screen_w = lv_display_get_horizontal_resolution(nullptr);
    st.screen_h = lv_display_get_vertical_resolution(nullptr);
    st.bottom = layout(ime_strip_height()).foot_rule;
    st.px = ui_px;
    return st;
}

void ui_voice_tick() { voice_overlay::tick(nea_voice_style()); }

bool ui_voice_key(int key) { return voice_overlay::handle_key(key); }

void ui_render(const AppState &state) {
    g_font_size = state.font_size > 0 ? state.font_size : kDefaultFontSize;
    lv_font_t *body = g_fonts.load(g_fonts.default_font_path(), g_font_size);
    lv_font_t *title = g_fonts.load(g_fonts.default_font_path(), g_font_size + 8);
    g_font = body ? body : (lv_font_t *)LV_FONT_DEFAULT;
    g_title_font = title ? title : g_font;

    g_hits.clear();
    lv_obj_clean(g_screen);
    g_record_image = nullptr;  // 上面那一清把它删了,别留个悬空指针

    const Geo geo = layout(ime_strip_height());
    // 全屏封面是唯一一个不带顶底栏的视图:整块屏就那一张图。
    if(state.mode == ViewMode::Cover) {
        draw_cover(geo);
        // 清屏把语音浮层一起清了,当场画回来(另一个出口在同名函数末尾)。
        voice_overlay::sync(nea_voice_style());
        return;
    }
    draw_header(state, geo);
    // 候选带占的是底栏上面的位置,正文区跟着缩,不会互相压。
    draw_ime_strip(geo);

    switch(state.mode) {
    case ViewMode::Menu: draw_menu(state, geo); break;
    case ViewMode::Login: draw_login(state, geo); break;
    case ViewMode::Search: draw_search(state, geo); break;
    case ViewMode::PlaylistSearch: draw_playlist_search(state, geo); break;
    case ViewMode::HotSearch: draw_hot_search(state, geo); break;
    case ViewMode::UserPlaylists:
        draw_playlists(state, geo, state.playlists,
                       state.profile.nickname.empty() ? "我的歌单" : state.profile.nickname + " 的歌单",
                       "没有歌单或尚未登录");
        break;
    case ViewMode::RecommendPlaylists:
        draw_playlists(state, geo, state.recommend_playlists, "每日推荐歌单", "暂无推荐歌单");
        break;
    case ViewMode::PlaylistSongs:
        draw_song_list(state, geo, state.playlist_songs, state.active_playlist_name, "歌单为空");
        break;
    case ViewMode::DailySongs:
        draw_song_list(state, geo, state.daily_songs, "每日推荐歌曲", "暂无每日推荐");
        break;
    case ViewMode::LocalMusic: draw_local_music(state, geo); break;
    case ViewMode::SimiSong:
        draw_song_list(state, geo, state.similar_songs,
                       state.similar_title.empty() ? "相似歌曲" : state.similar_title,
                       "暂无相似歌曲");
        break;
    case ViewMode::Heartbeat:
        draw_song_list(state, geo, state.heartbeat_songs,
                       state.heartbeat_title.empty() ? "心动模式" : state.heartbeat_title,
                       "暂无心动推荐");
        break;
    case ViewMode::PersonalFm: draw_personal_fm(state, geo); break;
    case ViewMode::Comments: draw_comments(state, geo); break;
    case ViewMode::CommentDetail: draw_comment_detail(state, geo); break;
    case ViewMode::Lyrics: draw_lyrics(state, geo); break;
    case ViewMode::Playlist: draw_queue(state, geo); break;
    case ViewMode::DownloadQueue: draw_download_queue(state, geo); break;
    case ViewMode::Settings: draw_settings(state, geo); break;
    case ViewMode::Help: draw_help(geo); break;
    default: draw_home(state, geo); break;
    }

    // lv_obj_clean(g_screen) 把挂在屏上的语音浮层也清掉了,画完当场抬回来。
    voice_overlay::sync(nea_voice_style());
}

bool ui_handle_tap(int x, int y, lv_obj_t *) {
    for(const Hit &hit : g_hits) {
        if(x < hit.x0 || x >= hit.x1 || y < hit.y0 || y >= hit.y1) continue;
        if(hit.candidate)
            app_key('0' + hit.value);  // 候选选中和按数字是同一条路,交给输入法
        else if(hit.key != 0)
            app_key(hit.key);
        else
            app_tap_row(hit.value);
        return true;
    }
    return false;
}

void ui_record_tick(bool playing, bool paused) {
    // 不在首页时那块图根本不存在 —— 顺带就不推进动画,省下每秒十几次全画布合成。
    if(g_record_image == nullptr) return;
    const ArmPose pose =
        !playing ? ArmPose::Rest : (paused ? ArmPose::Cue : ArmPose::Play);
    if(record_advance(app_now_ms(), pose)) lv_obj_invalidate(g_record_image);
}
