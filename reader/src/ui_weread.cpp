#include "ui_weread.h"

#include "app.h"
#include "key_codes.h"
#include "reader_page.h"
#include "theme.h"
#include "ui.h"
#include "ui_kit.h"
#include "ui_list.h"
#include "weread/weread_service.h"

#include <algorithm>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

// 微信读书那一屏。数据全在 weread_service 的快照里,这里只负责画和收键 ——
// 联网、下载、打包都在 worker 线程上,界面这一层不会阻塞。
//
// 一屏的形状基本由服务端的阶段决定(见 weread_service::Phase),只有详情页底下
// 那几种形态(动作列表 / 划线 / 简介)是界面自己的状态(Sub)。

namespace ui_weread {

namespace {

using weread_service::Phase;

enum class Sub { Actions, Browse, Intro };
Sub g_sub = Sub::Actions;

ui_list::Model g_shelf_model;
ui_list::Model g_chapter_model;
ui_list::Model g_browse_model;
ui_list::Model g_action_model;
// 和 g_action_model.rows 一一对应的动作号。
std::vector<int> g_action_ids;
// 详情页看着的是哪本书。换书了就把光标和子页归零。
std::string g_detail_title;

// 选章节范围的两端。-1 = 还没选。第一次回车记起点,第二次回车记终点并开工。
int g_first = -1;
int g_last = -1;

int g_browse_kind = 0;

// 简介那一页整页往下滚的像素偏移。拖动是按像素报的,余数攒着。
int g_intro_scroll = 0;
int g_intro_drag = 0;
// 上一次画出来的简介内容高,夹偏移范围要用它。
int g_intro_h = 0;

// 列表的拖动余数。和 ui_stats 一个路子。
int g_list_drag = 0;

enum ActionId {
    kRead = 0,
    kDownloadAll,
    kDownloadRange,
    kSyncProgress,
    kHighlightsHot,
    kHighlightsMine,
    kReviews,
    kIntro,
};

const char *const kBrowseTitles[] = {"热门划线", "我的划线", "热门书评"};
constexpr int kBrowseKindCount = 3;

int screen_w() { return lv_display_get_horizontal_resolution(nullptr); }

int title_h() { return ui_line_h() + ui_px(10); }
int strip_h() { return ui_line_h() + ui_px(20); }

int body_top() { return ui_home_top() + title_h(); }

bool has_strip() {
    // 详情页的动作列表自己滚,底下不留操作带;其余每一屏都有一个动作条。
    const Phase p = weread_service::phase();
    if(p == Phase::Detail) return g_sub != Sub::Actions;
    return true;
}

int body_bottom() { return ui_home_bottom() - (has_strip() ? strip_h() : 0); }

int cover_w() { return ui_px(110); }
int cover_h() { return ui_px(154); }

// 详情页里动作列表的起点:封面 + 一行简介预览往下。
int action_list_top() { return body_top() + cover_h() + ui_px(10) + ui_line_h() + ui_px(10); }

int list_visible() { return ui_list::visible_rows(body_top(), body_bottom()); }

// 拖动是按像素报的,列表只能整行滚 —— 攒着余数,把这次能凑出的整行数交出去。
int take_rows(int dy) {
    const int rh = ui_list::row_height();
    if(rh <= 0) return 0;
    g_list_drag += dy;
    const int rows = g_list_drag / rh;
    g_list_drag -= rows * rh;
    return rows;
}

void clamp_intro() {
    const int max_scroll = std::max(0, g_intro_h - (body_bottom() - body_top()));
    if(g_intro_scroll > max_scroll) g_intro_scroll = max_scroll;
    if(g_intro_scroll < 0) g_intro_scroll = 0;
}

// ------------------------------------------------------------------ 画件

struct StripAction {
    std::string label;
    std::function<void()> fn;
};

// 底下一整条操作带,平分给各个动作。点击落在哪格就是哪个动作。
void draw_strip(lv_obj_t *layer, const std::vector<StripAction> &actions) {
    if(actions.empty()) return;
    const int h = strip_h();
    const int y = ui_home_bottom() - h;
    const int n = (int)actions.size();
    ui_kit::box(layer, 0, y - 1, screen_w(), 1, g_theme.muted);
    for(int i = 0; i < n; ++i) {
        const int x = screen_w() * i / n;
        const int x1 = (i + 1 == n) ? screen_w() : screen_w() * (i + 1) / n;
        lv_obj_t *l = ui_kit::label(layer, actions[i].label, g_theme.accent);
        lv_obj_set_pos(l, x, y + ui_px(5));
        lv_obj_set_width(l, x1 - x);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        auto fn = actions[i].fn;
        ui_kit::hit(x, y, x1, ui_home_bottom(), [fn] {
            fn();
            app_invalidate();
        });
    }
}

// 一比一缩放进 bw x bh,居中。LVGL 这版没有 CONTAIN,自己算。
void draw_cover(lv_obj_t *layer, const std::string &path, int x, int y, int bw, int bh) {
    const std::string src = "S:" + path;
    lv_image_header_t info{};
    if(lv_image_decoder_get_info(src.c_str(), &info) != LV_RESULT_OK || info.w == 0 || info.h == 0)
        return;
    int w = bw, h = bh;
    if((long long)info.w * bh > (long long)info.h * bw) h = (int)((long long)info.h * bw / info.w);
    else w = (int)((long long)info.w * bh / info.h);
    if(w < 1) w = 1;
    if(h < 1) h = 1;

    lv_obj_t *img = lv_image_create(layer);
    lv_obj_remove_style_all(img);
    lv_image_set_src(img, src.c_str());
    lv_obj_set_size(img, w, h);
    lv_obj_set_pos(img, x + (bw - w) / 2, y + (bh - h) / 2);
}

// 页面顶上那一行:优先显示服务端当前那句话,没有就写屏名/进度。
void draw_title(lv_obj_t *layer) {
    std::string text = weread_service::message();
    // 下载页的正文里已经有一行进度(字号更大、下面还压着进度条),顶上那一行再
    // 落回 progress_text() 就是把同一句话说了两回。那一屏显示正在下的书名。
    if(text.empty() && weread_service::phase() == weread_service::Phase::Download)
        text = weread_service::book_title();
    if(text.empty()) text = weread_service::progress_text();
    if(text.empty()) text = "微信读书";
    lv_obj_t *l = ui_kit::label(layer, text, g_theme.heading);
    lv_obj_set_pos(l, ui_px(20), ui_home_top() + ui_px(2));
    lv_obj_set_width(l, screen_w() - ui_px(40));
    lv_obj_set_height(l, ui_line_h());  // 高度不钉住,LONG_DOT 会折行而不是截断
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
}

// ------------------------------------------------------------------ 列表

void build_shelf_model() {
    const std::vector<weread_service::ShelfItem> &items = weread_service::shelf();
    g_shelf_model.rows.clear();
    g_shelf_model.title = "书架 · " + std::to_string(items.size()) + " 本";
    for(const weread_service::ShelfItem &item : items) {
        ui_list::Row row;
        row.label = item.title.empty() ? std::string("(没有书名)") : item.title;
        row.value = item.author;
        if(item.downloaded) row.value += row.value.empty() ? "已下载" : " · 已下载";
        g_shelf_model.rows.push_back(std::move(row));
    }
}

void build_chapter_model() {
    const std::vector<weread_service::ChapterItem> &items = weread_service::chapters();
    g_chapter_model.rows.clear();
    g_chapter_model.title = "选范围 · " + std::to_string(items.size()) + " 章";
    for(size_t i = 0; i < items.size(); ++i) {
        const weread_service::ChapterItem &item = items[i];
        ui_list::Row row;
        // 序号写进标题,光标挪动的时候不至于看丢。
        char head[32];
        snprintf(head, sizeof(head), "%4u  ", (unsigned)(i + 1));
        row.label = std::string(head) + (item.title.empty() ? std::string("(无题)") : item.title);

        std::string value;
        if((int)i == g_first) value = "起点";
        if((int)i == g_last) value = value.empty() ? "终点" : "起点·终点";
        if(item.on_device) value += value.empty() ? "已在机上" : " · 已在机上";
        if(item.words > 0) {
            char w[32];
            snprintf(w, sizeof(w), "%u 字", (unsigned)item.words);
            value += value.empty() ? w : std::string(" · ") + w;
        }
        row.value = value;
        g_chapter_model.rows.push_back(std::move(row));
    }
}

void build_browse_model() {
    const std::vector<weread_service::BrowseItem> &items = weread_service::browse();
    g_browse_model.rows.clear();
    g_browse_model.title = kBrowseTitles[g_browse_kind < 0 || g_browse_kind >= kBrowseKindCount
                                           ? 0
                                           : g_browse_kind];
    if(g_browse_kind >= 0 && weread_service::browse_kind() != g_browse_kind) {
        g_browse_model.title += " · 正在取…";
        return;
    }
    g_browse_model.title += " · " + std::to_string(items.size()) + " 条";
    for(const weread_service::BrowseItem &item : items) {
        ui_list::Row row;
        // 划线常常是整段,列表里放一行就够 —— 过长的那截点开也没有详情页可看。
        row.label = item.text.empty() ? std::string("(空)") : item.text;
        if(!item.author.empty()) row.value = item.author + " · ";
        row.value += item.chapter;
        g_browse_model.rows.push_back(std::move(row));
    }
}

void build_action_model() {
    const bool on_device = weread_service::book_on_device();
    g_action_model.rows.clear();
    g_action_ids.clear();
    g_action_model.title = "这本书";

    struct Item {
        const char *label;
        const char *value;
        bool enabled;
        int id;
    };
    const Item items[] = {
        {"开始阅读", on_device ? "" : "还没下载", on_device, kRead},
        {"下载全书", on_device ? "会覆盖" : "", true, kDownloadAll},
        {"选择章节下载", "", true, kDownloadRange},
        {"同步进度", "", true, kSyncProgress},
        {"热门划线", "", true, kHighlightsHot},
        {"我的划线", "", true, kHighlightsMine},
        {"热门书评", "", true, kReviews},
        {"看简介", "", true, kIntro},
    };
    for(const Item &item : items) {
        ui_list::Row row;
        row.label = item.label;
        row.value = item.value;
        row.enabled = item.enabled;
        g_action_model.rows.push_back(std::move(row));
        g_action_ids.push_back(item.id);
    }
}

// ------------------------------------------------------------------ 动作

void request_sync() {
    // 这本书正开在阅读页里的话,界面手里的位置最准;否则交给服务端拿目录换算。
    float fraction = -1.0f;
    uint32_t toc = 0, offset = 0;
    const std::string &path = weread_service::book_path();
    if(!path.empty() && reader_page::is_open() && reader_page::path() == path) {
        fraction = (float)reader_page::percent() / 100.0f;
        const int chapter = reader_page::chapter_index();
        const int offset_in_chapter = reader_page::char_offset();
        if(chapter > 0) toc = (uint32_t)chapter;
        if(offset_in_chapter > 0) offset = (uint32_t)offset_in_chapter;
    }
    weread_service::sync_progress(fraction, toc, offset);
}

void open_browse(int kind) {
    g_browse_kind = kind;
    g_sub = Sub::Browse;
    g_browse_model.sel = 0;
    g_browse_model.scroll = 0;
    weread_service::load_browse(kind);
}

void back_to_detail() {
    g_sub = Sub::Actions;
    weread_service::refresh_detail();
}

void activate_action(int id) {
    switch(id) {
    case kRead: {
        const std::string &path = weread_service::book_path();
        if(path.empty()) {
            ui_notice("这本书还没下载");
            return;
        }
        ui_open_reader(path);
        break;
    }
    case kDownloadAll: weread_service::begin_download(true); break;
    case kDownloadRange: weread_service::begin_download(false); break;
    case kSyncProgress: request_sync(); break;
    case kHighlightsHot: open_browse(0); break;
    case kHighlightsMine: open_browse(1); break;
    case kReviews: open_browse(2); break;
    case kIntro:
        g_sub = Sub::Intro;
        g_intro_scroll = 0;
        g_intro_drag = 0;
        break;
    default: break;
    }
}

// 选章节范围:第一次回车记起点,第二次回车记终点并开工。
void mark_chapter(int index) {
    if(index < 0 || index >= (int)weread_service::chapters().size()) return;
    if(g_first < 0) {
        g_first = index;
        g_last = -1;
        ui_notice("再选最后一章");
        return;
    }
    int first = g_first, last = index;
    if(last < first) std::swap(first, last);
    g_first = first;
    g_last = last;
    weread_service::set_chapter_range((uint32_t)first, (uint32_t)last);
}

// 阶段一变,界面里的子页和光标就得跟着归位 —— 否则从划线退回来还停在划线的
// 光标上,下一页章节范围还留着上一本的记号。
void sync_state() {
    static Phase last = Phase::Idle;
    const Phase p = weread_service::phase();
    if(p != last) {
        last = p;
        if(p != Phase::Detail && p != Phase::Browse) {
            g_sub = Sub::Actions;
            g_intro_scroll = 0;
            g_intro_drag = 0;
        }
        if(p != Phase::Chapters) {
            g_first = -1;
            g_last = -1;
        }
        g_list_drag = 0;
    }
    if(g_detail_title != weread_service::book_title()) {
        g_detail_title = weread_service::book_title();
        g_sub = Sub::Actions;
        g_action_model.sel = 0;
        g_action_model.scroll = 0;
        g_intro_scroll = 0;
        g_intro_drag = 0;
    }
}

// ------------------------------------------------------------------ 各屏

void draw_disclaimer(lv_obj_t *layer) {
    const int pad = ui_px(24);
    lv_obj_t *l = ui_kit::label(layer,
                                "微信读书不是官方接口,随时可能失效。\n\n"
                                "登录凭据只存在本机 ~/.typix-reader/weread 下面,\n"
                                "不会发给微信读书服务器之外的任何地方。\n\n"
                                "下载下来的书只给自己看,别往外传。",
                                g_theme.fg);
    lv_obj_set_pos(l, pad, body_top() + ui_px(10));
    lv_obj_set_width(l, screen_w() - pad * 2);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
}

void draw_login(lv_obj_t *layer) {
    const std::string &url = weread_service::qr_url();
    // 边长按剩下的地方算,不写死:界面字号调大之后 ui_px() 会一起放大,写死的
    // 300 能顶到操作带和 tab 栏上去。
    const int hint_h = ui_line_h() * 2 + ui_px(30);   // 说明占两行再加两头的空
    const int slack = ui_px(20);                      // 白底下沿到下一条边线的空
    int qr = std::min(screen_w() - ui_px(120), (body_bottom() - body_top()) - hint_h - slack);
    if(qr < ui_px(80)) qr = ui_px(80);
    const int x = (screen_w() - qr) / 2;
    const int y = body_top() + ui_px(12);

    if(url.empty()) {
        lv_obj_t *w = ui_kit::label(layer, "正在要二维码…", g_theme.muted);
        lv_obj_set_pos(w, ui_px(24), y);
        return;
    }
    // 二维码白底黑点,不跟主题反色 —— 手机扫不出来就白搭。
    ui_kit::box(layer, x - ui_px(10), y - ui_px(10), qr + ui_px(20), qr + ui_px(20),
                lv_color_hex(0xffffff));
    lv_obj_t *code = lv_qrcode_create(layer);
    lv_qrcode_set_size(code, qr);
    lv_qrcode_set_dark_color(code, lv_color_hex(0x000000));
    lv_qrcode_set_light_color(code, lv_color_hex(0xffffff));
    lv_obj_set_pos(code, x, y);
    lv_qrcode_update(code, url.c_str(), (uint32_t)url.size());

    lv_obj_t *hint =
        ui_kit::label(layer, "打开微信,扫一扫这个码登录。登录状态会留在本机。", g_theme.muted);
    lv_obj_set_pos(hint, ui_px(24), y + qr + ui_px(20));
    lv_obj_set_width(hint, screen_w() - ui_px(48));
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
}

void draw_shelf(lv_obj_t *layer) {
    if(weread_service::shelf().empty()) {
        lv_obj_t *hint = ui_kit::label(layer, "书架上还没有书。按「刷新书架」登录并同步一次。",
                                       g_theme.muted);
        lv_obj_set_pos(hint, ui_px(24), body_top() + ui_px(10));
        lv_obj_set_width(hint, screen_w() - ui_px(48));
        lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
        return;
    }
    build_shelf_model();
    g_shelf_model.clamp(list_visible());
    ui_list::draw(layer, g_shelf_model, body_top(), body_bottom(),
                  [](int index) { weread_service::open_detail((std::size_t)index); });
}

void draw_detail(lv_obj_t *layer) {
    const int pad = ui_px(20);
    const int cw = cover_w(), ch = cover_h();

    const std::string &cover = weread_service::book_cover_path();
    if(!cover.empty()) {
        draw_cover(layer, cover, pad, body_top(), cw, ch);
    } else {
        lv_obj_t *ph = ui_kit::box(layer, pad, body_top(), cw, ch, g_theme.bg);
        lv_obj_set_style_border_width(ph, 1, 0);
        lv_obj_set_style_border_color(ph, g_theme.muted, 0);
        lv_obj_t *t = ui_kit::label(layer, "没有封面", g_theme.muted);
        lv_obj_align_to(t, ph, LV_ALIGN_CENTER, 0, 0);
    }

    const int ix = pad + cw + ui_px(20);
    const int iw = screen_w() - ix - pad;
    lv_obj_t *title = ui_kit::label(layer, weread_service::book_title(), g_theme.heading);
    lv_obj_set_pos(title, ix, body_top());
    lv_obj_set_width(title, iw);
    lv_obj_set_height(title, ui_line_h());  // 高度不钉住,LONG_DOT 会折行而不是截断
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);

    lv_obj_t *author = ui_kit::label(layer, weread_service::book_author(), g_theme.muted);
    lv_obj_set_pos(author, ix, body_top() + ui_line_h());
    lv_obj_set_width(author, iw);
    lv_obj_set_height(author, ui_line_h());
    lv_label_set_long_mode(author, LV_LABEL_LONG_DOT);

    // newRating 是「百分之几」那种整数,850 就是 8.5 分。
    const int rating = weread_service::book_rating();
    const int rating_count = weread_service::book_rating_count();
    const char *state = weread_service::book_on_device() ? "已下载" : "未下载";
    char head[128];
    if(rating > 0) snprintf(head, sizeof(head), "评分 %.1f · %d 人评 · %s", rating / 100.0,
                            rating_count, state);
    else snprintf(head, sizeof(head), "%s", state);
    lv_obj_t *line = ui_kit::label(layer, head, g_theme.muted);
    lv_obj_set_pos(line, ix, body_top() + ui_line_h() * 2 + ui_px(4));
    lv_obj_set_width(line, iw);
    lv_obj_set_height(line, ui_line_h());
    lv_label_set_long_mode(line, LV_LABEL_LONG_DOT);

    const std::string &intro = weread_service::book_intro();
    lv_obj_t *preview = ui_kit::label(layer, intro.empty() ? std::string("(没有简介)") : intro,
                                      g_theme.muted);
    lv_obj_set_pos(preview, pad, body_top() + ch + ui_px(10));
    lv_obj_set_width(preview, screen_w() - pad * 2);
    lv_obj_set_height(preview, ui_line_h());
    lv_label_set_long_mode(preview, LV_LABEL_LONG_DOT);

    build_action_model();
    const int visible = ui_list::visible_rows(action_list_top(), body_bottom());
    g_action_model.clamp(visible);
    ui_list::draw(layer, g_action_model, action_list_top(), body_bottom(), [](int index) {
        if(index < 0 || index >= (int)g_action_ids.size()) return;
        activate_action(g_action_ids[index]);
    });
}

void draw_chapters(lv_obj_t *layer) {
    if(weread_service::chapters().empty()) {
        lv_obj_t *hint = ui_kit::label(layer, "这本书没有章节列表。", g_theme.muted);
        lv_obj_set_pos(hint, ui_px(24), body_top() + ui_px(10));
        return;
    }
    build_chapter_model();
    g_chapter_model.clamp(list_visible());
    ui_list::draw(layer, g_chapter_model, body_top(), body_bottom(), [](int index) {
        mark_chapter(index);
    });
}

void draw_download(lv_obj_t *layer) {
    const int pad = ui_px(24);
    const int w = screen_w() - pad * 2;
    const int y = body_top() + ui_px(60);
    const int pct = weread_service::progress_percent();

    const std::string &text = weread_service::progress_text();
    lv_obj_t *l = ui_kit::label(layer, text.empty() ? std::string("正在准备…") : text,
                                g_theme.heading);
    lv_obj_set_pos(l, pad, y);
    lv_obj_set_width(l, w);
    lv_obj_set_height(l, ui_line_h());  // 高度不钉住,LONG_DOT 会折行而不是截断
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);

    const int bar_y = y + ui_line_h() + ui_px(16);
    const int bar_h = ui_px(16);
    ui_kit::box(layer, pad, bar_y, w, bar_h, g_theme.muted);
    if(pct > 0) ui_kit::box(layer, pad, bar_y, w * pct / 100, bar_h, g_theme.accent);

    char buf[32];
    if(pct >= 0) snprintf(buf, sizeof(buf), "%d%%", pct);
    else snprintf(buf, sizeof(buf), "进度还不确定");
    lv_obj_t *pv = ui_kit::label(layer, buf, g_theme.fg);
    lv_obj_set_pos(pv, pad, bar_y + bar_h + ui_px(12));
}

void draw_browse(lv_obj_t *layer) {
    const bool loading = weread_service::browse_kind() != g_browse_kind;
    if(loading) {
        lv_obj_t *hint = ui_kit::label(layer, "正在取…", g_theme.muted);
        lv_obj_set_pos(hint, ui_px(24), body_top() + ui_px(10));
        return;
    }
    if(weread_service::browse().empty()) {
        lv_obj_t *hint = ui_kit::label(layer,
                                       weread_service::browse_limited()
                                           ? "这本书的划线还没缓存下来。"
                                           : "这一类还没有内容。",
                                       g_theme.muted);
        lv_obj_set_pos(hint, ui_px(24), body_top() + ui_px(10));
        lv_obj_set_width(hint, screen_w() - ui_px(48));
        lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
        return;
    }
    build_browse_model();
    g_browse_model.clamp(list_visible());
    ui_list::draw(layer, g_browse_model, body_top(), body_bottom(), nullptr);
}

void draw_intro(lv_obj_t *layer) {
    const int pad = ui_px(24);
    const int top = body_top();
    const int bottom = body_bottom();

    lv_obj_t *body = lv_obj_create(layer);
    lv_obj_remove_style_all(body);
    lv_obj_set_pos(body, 0, top);
    lv_obj_set_size(body, screen_w(), bottom - top);
    lv_obj_clear_flag(body, LV_OBJ_FLAG_SCROLLABLE);

    const std::string &intro = weread_service::book_intro();
    lv_obj_t *l = ui_kit::label(body, intro.empty() ? std::string("这本书没有简介。") : intro,
                                g_theme.fg);
    lv_obj_set_pos(l, pad, -g_intro_scroll);
    lv_obj_set_width(l, screen_w() - pad * 2);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_update_layout(l);
    g_intro_h = lv_obj_get_height(l) + ui_px(24);
}

void draw_sync_choice(lv_obj_t *layer) {
    const int pad = ui_px(24);
    lv_obj_t *l = ui_kit::label(layer, weread_service::sync_text(), g_theme.fg);
    lv_obj_set_pos(l, pad, body_top() + ui_px(20));
    lv_obj_set_width(l, screen_w() - pad * 2);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);

    lv_obj_t *hint = ui_kit::label(layer, "以云端为准会把阅读位置拨到云端那边;以本地为准则是把"
                                          "本机的位置传上去。",
                                   g_theme.muted);
    lv_obj_set_pos(hint, pad, body_top() + ui_px(20) + ui_line_h() * 2 + ui_px(20));
    lv_obj_set_width(hint, screen_w() - pad * 2);
    lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
}

void draw_message_page(lv_obj_t *layer, const char *text) {
    const int pad = ui_px(24);
    lv_obj_t *l = ui_kit::label(layer, text, g_theme.muted);
    lv_obj_set_pos(l, pad, body_top() + ui_px(10));
    lv_obj_set_width(l, screen_w() - pad * 2);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
}

void draw_impl(lv_obj_t *layer) {
    sync_state();
    draw_title(layer);

    const Phase p = weread_service::phase();

    // 详情页底下的划线那一屏单拎出来:它的阶段名会被服务端改成 Browse,其余两屏
    // 都还停在 Detail 上。
    if((p == Phase::Detail || p == Phase::Browse) && g_sub == Sub::Browse) {
        draw_browse(layer);
        std::vector<StripAction> actions;
        for(int i = 0; i < kBrowseKindCount; ++i) {
            const int kind = i;
            actions.push_back({kBrowseTitles[i], [kind] { open_browse(kind); }});
        }
        actions.push_back({"返回", [] { back_to_detail(); }});
        draw_strip(layer, actions);
        return;
    }
    if(p == Phase::Detail && g_sub == Sub::Intro) {
        draw_intro(layer);
        draw_strip(layer, {{"返回", [] { g_sub = Sub::Actions; }}});
        return;
    }

    switch(p) {
    case Phase::Disclaimer:
        draw_disclaimer(layer);
        draw_strip(layer, {{"不同意,先不用了", [] { weread_service::logout(); }},
                           {"同意并继续", [] { weread_service::accept_disclaimer(); }}});
        break;

    case Phase::Login:
        draw_login(layer);
        draw_strip(layer, {{"取消", [] { weread_service::cancel(); }}});
        break;

    case Phase::Shelf:
        draw_shelf(layer);
        draw_strip(layer, {{"刷新书架 (r)", [] { weread_service::sync_shelf(false); }},
                           {"下载封面 (c)", [] { weread_service::sync_shelf(true); }},
                           {"退出登录 (x)", [] { weread_service::logout(); }}});
        break;

    case Phase::Detail:
        draw_detail(layer);
        break;

    case Phase::Chapters:
        draw_chapters(layer);
        draw_strip(layer, {{"取消", [] { weread_service::cancel(); }}});
        break;

    case Phase::Download:
        draw_download(layer);
        draw_strip(layer, {{"取消", [] { weread_service::cancel(); }}});
        break;

    case Phase::SyncChoice:
        draw_sync_choice(layer);
        draw_strip(layer, {{"以云端为准", [] { weread_service::resolve_sync(false); }},
                           {"以本地为准", [] { weread_service::resolve_sync(true); }}});
        break;

    case Phase::Error:
        draw_message_page(layer, weread_service::message().c_str());
        // 出错之后得有路可走 —— 本地有书架的话别把人困在这一屏上。
        draw_strip(layer, {{"重试登录", [] { weread_service::sync_shelf(false); }},
                           {"回书架", [] { weread_service::load_shelf_from_disk(); }},
                           {"退出登录", [] { weread_service::logout(); }}});
        break;

    case Phase::Idle:
    case Phase::Browse:
    default:
        if(weread_service::shelf().empty()) {
            draw_message_page(layer,
                              "还没登录。扫码之后书架和阅读进度会同步过来,书也能下到本机。");
            draw_strip(layer, {{"扫码登录", [] { weread_service::sync_shelf(false); }}});
        } else {
            // 本地有书架、只是还没跟云端对过 —— 按书架画,操作带照旧。
            draw_shelf(layer);
            draw_strip(layer, {{"刷新书架 (r)", [] { weread_service::sync_shelf(false); }},
                               {"下载封面 (c)", [] { weread_service::sync_shelf(true); }},
                               {"退出登录 (x)", [] { weread_service::logout(); }}});
        }
        break;
    }
}

}  // namespace

// ================================================================== 对外

void enter() {
    g_sub = Sub::Actions;
    g_list_drag = 0;
    const Phase p = weread_service::phase();
    // 只有闲着的时候才去翻本地书架 —— 正在扫码/下载的时候翻一下会把阶段顶掉。
    if(p == Phase::Idle || p == Phase::Error) weread_service::load_shelf_from_disk();
    app_invalidate();
}

void draw(lv_obj_t *layer) { draw_impl(layer); }

bool key(int k) {
    const Phase p = weread_service::phase();

    if(p == Phase::Disclaimer) {
        if(k == '\n' || k == '\r' || k == KEY_LSHIFT_TAP) {
            weread_service::accept_disclaimer();
            return true;
        }
        return false;
    }

    if(p == Phase::Login) {
        if(k == 27 || k == 'q' || k == 'Q') {
            weread_service::cancel();
            return true;
        }
        return false;
    }

    if(p == Phase::Download) {
        if(k == 27 || k == 'q' || k == 'Q') {
            weread_service::cancel();
            return true;
        }
        return false;
    }

    if(p == Phase::Error) {
        // 出错那一屏平时只能靠底下那条带子出去。Esc/退格回本地书架。
        if(k == 27 || k == 'q' || k == 'Q' || k == 8 || k == 127) {
            weread_service::load_shelf_from_disk();
            return true;
        }
        return false;
    }

    if(p == Phase::SyncChoice) {
        if(k == KEY_RIGHT || k == '\n' || k == '\r' || k == KEY_LSHIFT_TAP) {
            weread_service::resolve_sync(true);
            return true;
        }
        if(k == KEY_LEFT || k == 27 || k == 'q' || k == 'Q') {
            weread_service::resolve_sync(false);
            return true;
        }
        return false;
    }

    if(p == Phase::Shelf || p == Phase::Idle) {
        if(k == 'r' || k == 'R') {
            weread_service::sync_shelf(false);
            return true;
        }
        if(k == 'c' || k == 'C') {
            weread_service::sync_shelf(true);
            return true;
        }
        if(k == 'x' || k == 'X') {
            weread_service::logout();
            return true;
        }
        if(weread_service::shelf().empty()) {
            if(k == '\n' || k == '\r' || k == KEY_LSHIFT_TAP) {
                weread_service::sync_shelf(false);
                return true;
            }
            return false;
        }
        build_shelf_model();
        const int chosen = ui_list::key(g_shelf_model, k, list_visible());
        if(chosen == -2) return false;
        if(chosen < 0) return false;  // Esc/backspace:交给上层切 tab
        weread_service::open_detail((std::size_t)chosen);
        return true;
    }

    if(p == Phase::Chapters) {
        if(k == 27 || k == 'q' || k == 'Q') {
            weread_service::cancel();
            return true;
        }
        // 选错了重来。
        if(k == 8 || k == 127 || k == KEY_LEFT) {
            g_first = -1;
            g_last = -1;
            return true;
        }
        build_chapter_model();
        const int chosen = ui_list::key(g_chapter_model, k, list_visible());
        if(chosen == -2) return false;
        if(chosen < 0) return true;
        mark_chapter(chosen);
        return true;
    }

    // 详情页底下的划线那一屏。阶段名可能停在 Detail,也可能被服务端改成 Browse。
    if((p == Phase::Detail || p == Phase::Browse) && g_sub == Sub::Browse) {
        if(k == KEY_LEFT || k == KEY_RIGHT) {
            open_browse(k == KEY_LEFT ? (g_browse_kind + kBrowseKindCount - 1) % kBrowseKindCount
                                      : (g_browse_kind + 1) % kBrowseKindCount);
            return true;
        }
        if(k == 27 || k == 'q' || k == 'Q' || k == 8 || k == 127) {
            back_to_detail();
            return true;
        }
        build_browse_model();
        if(ui_list::key(g_browse_model, k, list_visible()) == -2) return false;
        return true;
    }

    if(p == Phase::Detail && g_sub == Sub::Intro) {
        const int page = std::max(ui_line_h(), body_bottom() - body_top());
        switch(k) {
        case 27:
        case 'q':
        case 'Q':
        case 8:
        case 127: g_sub = Sub::Actions; break;
        case KEY_UP: g_intro_scroll -= ui_px(40); break;
        case KEY_DOWN: g_intro_scroll += ui_px(40); break;
        case KEY_PAGE_UP: g_intro_scroll -= page; break;
        case KEY_PAGE_DOWN: g_intro_scroll += page; break;
        case KEY_HOME: g_intro_scroll = 0; break;
        case KEY_END: g_intro_scroll = 1 << 20; break;  // clamp_intro 会夹回来
        default: return false;
        }
        clamp_intro();
        return true;
    }

    if(p == Phase::Detail) {
        build_action_model();
        const int visible = ui_list::visible_rows(action_list_top(), body_bottom());
        g_action_model.clamp(visible);
        const int chosen = ui_list::key(g_action_model, k, visible);
        if(chosen == -2) return false;
        // 返回键(✕)到这儿:详情页底下没有动作带,离开这一屏原本只能靠切 tab,
        // 退不回上面那张书架列表。回到列表 = 重新读一遍本地 shelf.bin,不联网。
        if(chosen < 0) {
            weread_service::load_shelf_from_disk();
            return true;
        }
        if(chosen < (int)g_action_ids.size()) activate_action(g_action_ids[chosen]);
        return true;
    }

    return false;
}

void drag(int dy) {
    if(dy == 0) return;
    const Phase p = weread_service::phase();

    if(p == Phase::Detail && g_sub == Sub::Intro) {
        g_intro_drag = 0;
        g_intro_scroll -= dy;
        clamp_intro();
        return;
    }

    const int rows = take_rows(dy);
    if(rows == 0) return;

    ui_list::Model *model = nullptr;
    int visible = 1;
    if(p == Phase::Shelf || p == Phase::Idle) {
        build_shelf_model();
        model = &g_shelf_model;
        visible = list_visible();
    } else if(p == Phase::Chapters) {
        build_chapter_model();
        model = &g_chapter_model;
        visible = list_visible();
    } else if(p == Phase::Browse || (p == Phase::Detail && g_sub == Sub::Browse)) {
        build_browse_model();
        model = &g_browse_model;
        visible = list_visible();
    } else if(p == Phase::Detail && g_sub == Sub::Actions) {
        build_action_model();
        model = &g_action_model;
        visible = ui_list::visible_rows(action_list_top(), body_bottom());
    }
    if(model == nullptr || !model->usable()) return;
    for(int i = 0; i < std::abs(rows); ++i)
        ui_list::key(*model, rows > 0 ? KEY_UP : KEY_DOWN, visible);
    app_invalidate();
}

}  // namespace ui_weread
