// 浏览栈:源选择 → Setup / Libraries / Items / Detail。1024x768 重排(上游是 800x340)。
//
// 两个和上游不同的做法,都是有意的:
//
//  1. **按钮回调只改状态、置 dirty_,不在回调里重建界面。** 重建(以及随之而来的
//     lv_obj_clean)统一放到 tick() 里做。在事件回调里删掉正在派发事件的对象是 LVGL 的
//     雷区,bilibili 也是这么绕的(那边叫 mark_dirty)。触摸由 LVGL 自己的 pointer indev
//     派发给各控件,所以每个按钮挂自己的 CLICKED 回调就够;实体键盘走 app_handle_key →
//     handle_key(),这里自己维护「当前高亮按钮」的下标(上游的 physical_buttons 那套)。
//
//  2. **异步一律一条在飞**。work() 起一个 std::async,busy_ 期间吞掉所有按键。和上游
//     同一个模式 —— MediaClient 不是线程安全的,net.cpp 按 origin 串行化,同一时刻只能
//     有一条请求。
#include "ui_browse.h"

#include "app.h"
#include "font_manager.h"
#include "key_codes.h"
#include "net.h"
#include "smb.h"
#include "typix_voice.h"
#include "voice_hold.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace ui_browse {
namespace {

constexpr int kEnter = 10, kEnter2 = 13, kEsc = 27;

// ---- 版面(1024x768)-------------------------------------------------------
constexpr int kContentX = 16, kContentY = 68, kContentW = 992, kContentH = 572;
constexpr int kStatusY = 652, kHintY = 706;

// Items 的网格:右侧 760 宽正好放下 4 张 184 的卡片(4*184+3*8=760)。一页 4x2 = 8 张。
constexpr int kBrowseX = 220, kBrowseY = 12, kBrowseW = 760, kBrowseH = 548;
constexpr int kCardW = 184, kCardH = 240, kCardPitchX = 192, kCardPitchY = 244;
constexpr int kColumns = 4, kRows = 2;
constexpr int kPageSize = kColumns * kRows;
// emby_client.cpp 请求封面时写的就是 Width=140&Height=194,所以显示框也按这个尺寸摆
// (LVGL 9 没有 v8 的 CONTAIN 了,只有 STRETCH —— 尺寸一样时它不做变换,等于原样贴)。
constexpr int kPosterW = 140, kPosterH = 194;

enum class View { Sources, Setup, Libraries, Items, Detail, Shares, ShareEdit, SmbFiles };

MediaClient client_;
lv_obj_t *root_ = nullptr;
lv_obj_t *content_ = nullptr;
lv_obj_t *status_ = nullptr;
lv_obj_t *hint_ = nullptr;
lv_obj_t *dot_ = nullptr;
lv_obj_t *kind_ = nullptr;  // Setup 的 Emby/Jellyfin 切换、共享表单的版本切换
const lv_font_t *heading_font_ = nullptr;
const lv_font_t *small_font_ = nullptr;

// 输入框的正文以这里为准:所有按键都从 handle_key 过,所以不必回读 textarea。
// 重建界面(换焦点、切类型)时用它把内容填回去。Setup(3 个)和共享表单(6 个)共用
// 这一套 —— field_values_ 里的指针就指向下面这些字符串。
std::string field_server_, field_user_, field_pass_;
std::string setup_type_ = "Emby";
int focus_field_ = -1;  // -1 = 没有输入框聚焦;否则是 fields_ 的下标
std::vector<lv_obj_t *> fields_;
std::vector<std::string *> field_values_;
// 在最后一个输入框上再按一次 Enter 干什么(登录 / 保存共享)。
std::function<void()> field_submit_;

Json libraries_ = Json::array();
Json rows_ = Json::array();
size_t library_index_ = 0, item_index_ = 0;
int total_items_ = 0, page_ = 0;
std::string parent_id_, title_ = "视频";
View view_ = View::Sources;
bool loading_ = false;

// ---- SMB 网络共享 ----------------------------------------------------------
std::vector<smb::Share> shares_;
size_t share_index_ = 0;
// 编辑表单的正文。edit_index_ < 0 = 新增。
std::string edit_name_, edit_host_, edit_share_, edit_user_, edit_pass_, edit_domain_;
std::string edit_vers_;
int edit_index_ = -1;
int version_index_ = 0;
// 目录浏览
std::string smb_path_, smb_root_, smb_share_name_;
std::vector<smb::Entry> smb_entries_;

// 没填显示名时(手工改过配置文件)拿连接串顶,免得列表里是一行空白。
std::string share_label(const smb::Share &share) {
    return share.name.empty() ? share.host + "/" + share.share : share.name;
}

std::vector<lv_obj_t *> buttons_;
size_t button_index_ = 0;

std::future<Json> job_;
std::function<void(Json)> done_;
bool busy_ = false;
bool dirty_ = false;

bool play_pending_ = false;
ui_player::Request play_req_;

// ---- 小工具 ---------------------------------------------------------------

std::string effective_type() {
    const std::string token = client_.config.value("token", std::string());
    if (!token.empty()) return client_.config.value("type", std::string("Emby"));
    return setup_type_;
}

lv_color_t accent() {
    return lv_color_hex(effective_type() == "Jellyfin" ? 0x00a4dc : 0x52b54b);
}

void init_fonts() {
    if (heading_font_ && small_font_) return;
    const std::string path = g_fonts.current_path();
    const int size = g_fonts.current_size() > 0 ? g_fonts.current_size() : 24;
    if (!path.empty()) {
        heading_font_ = g_fonts.load_styled(path, size + 6, FontStyle::Normal);
        small_font_ = g_fonts.load_styled(path, std::max(12, size - 8), FontStyle::Normal);
    }
    if (!heading_font_) heading_font_ = app_font();
    if (!small_font_) small_font_ = app_font();
}

lv_obj_t *label(lv_obj_t *parent, const std::string &text, int x, int y, int w) {
    lv_obj_t *o = lv_label_create(parent);
    lv_label_set_text(o, text.c_str());
    lv_obj_set_pos(o, x, y);
    lv_obj_set_width(o, w);
    lv_label_set_long_mode(o, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(o, app_font(), 0);
    return o;
}

void set_label(lv_obj_t *l, const std::string &text) {
    if (l) lv_label_set_text(l, text.c_str());
}

void set_button_text(lv_obj_t *button, const std::string &text) {
    if (button && lv_obj_get_child_count(button) > 0)
        lv_label_set_text(lv_obj_get_child(button, 0), text.c_str());
}

void set_status(const std::string &text) { set_label(status_, text); }
void set_hint(const std::string &text) { set_label(hint_, text); }

void reset_nav() {
    buttons_.clear();
    button_index_ = 0;
}

// 键盘高亮:当前那个画一圈蓝边。
void paint_nav() {
    for (size_t i = 0; i < buttons_.size(); ++i) {
        if (!lv_obj_is_valid(buttons_[i])) continue;
        lv_obj_set_style_outline_width(buttons_[i], i == button_index_ ? 2 : 0, 0);
        lv_obj_set_style_outline_color(buttons_[i], lv_color_hex(0x79caff), 0);
    }
}

lv_obj_t *button(lv_obj_t *parent, const std::string &text, int x, int y, int w, int h,
                 lv_event_cb_t cb = nullptr, void *arg = nullptr, bool nav = true) {
    lv_obj_t *o = lv_button_create(parent);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, lv_color_hex(0x101b25), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(o, 1, 0);
    lv_obj_set_style_border_color(o, lv_color_hex(0x243440), 0);
    lv_obj_set_style_radius(o, 8, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_set_style_text_font(o, app_font(), 0);
    lv_obj_t *l = lv_label_create(o);
    lv_label_set_text(l, text.c_str());
    lv_obj_set_width(l, w - 16);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(l);
    if (cb) lv_obj_add_event_cb(o, cb, LV_EVENT_CLICKED, arg);
    if (nav) buttons_.push_back(o);
    return o;
}

// 建一个输入框并登记进 fields_/field_values_ —— 焦点切换、按键输入、以及触摸命中
// 判断都按这张表走,所以每建一个就必须登记一次。
lv_obj_t *field(lv_obj_t *parent, std::string *value, int x, int y, int w, bool secret) {
    lv_obj_t *o = lv_textarea_create(parent);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, 52);
    lv_obj_set_style_bg_color(o, lv_color_hex(0x0a1119), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(o, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_border_width(o, 1, 0);
    lv_obj_set_style_border_color(o, lv_color_hex(0x243440), 0);
    lv_obj_set_style_border_color(o, accent(), LV_STATE_FOCUSED);
    lv_obj_set_style_radius(o, 7, 0);
    lv_obj_set_style_text_font(o, app_font(), 0);
    lv_textarea_set_one_line(o, true);
    lv_textarea_set_text(o, value->c_str());
    lv_textarea_set_password_mode(o, secret);
    fields_.push_back(o);
    field_values_.push_back(value);
    return o;
}

// 时间:Emby 的 ticks(100ns)折成 h:mm:ss / m:ss。
std::string clock_text(int64_t ticks) {
    const int64_t t = std::max<int64_t>(0, ticks / 10000000);
    char buffer[40];
    if (t >= 3600)
        std::snprintf(buffer, sizeof buffer, "%lld:%02lld:%02lld", (long long)(t / 3600),
                      (long long)(t / 60 % 60), (long long)(t % 60));
    else
        std::snprintf(buffer, sizeof buffer, "%02lld:%02lld", (long long)(t / 60),
                      (long long)(t % 60));
    return buffer;
}

// ---- SMB 版本(方言)-------------------------------------------------------

const char *const kVersLabels[] = {"自动", "1.0", "2.0", "2.1", "3.0", "3.02", "3.1.1"};
const char *const kVersValues[] = {"", "1.0", "2.0", "2.1", "3.0", "3.02", "3.1.1"};
constexpr int kVersionCount = 7;

int version_index(const std::string &vers) {
    for (int i = 0; i < kVersionCount; ++i)
        if (vers == kVersValues[i]) return i;
    return 0;
}

// 表单里的前后空格基本都是误触;密码除外(空格在 mount 数据里不特殊,也可能是密码的
// 一部分,trim 掉就等于把密码改错了)。
std::string trim_copy(const std::string &s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) --b;
    return s.substr(a, b - a);
}

// 共享列表/目录浏览会长过一屏,让 content_ 竖着滚(媒体库那种固定版面不需要)。
void allow_scroll() {
    lv_obj_add_flag(content_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(content_, LV_DIR_VER);
    lv_obj_set_style_pad_bottom(content_, 8, 0);
}

// ---- 界面骨架 -------------------------------------------------------------

void build_base(const std::string &heading) {
    reset_nav();
    focus_field_ = -1;
    kind_ = nullptr;
    fields_.clear();
    field_values_.clear();
    field_submit_ = {};
    lv_obj_clean(root_);
    lv_obj_set_style_text_font(root_, app_font(), 0);

    dot_ = lv_obj_create(root_);
    lv_obj_remove_style_all(dot_);
    lv_obj_set_pos(dot_, 24, 24);
    lv_obj_set_size(dot_, 14, 14);
    lv_obj_set_style_radius(dot_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(dot_, accent(), 0);
    lv_obj_set_style_bg_opa(dot_, LV_OPA_COVER, 0);

    lv_obj_t *h = label(root_, heading, 52, 14, 940);
    lv_obj_set_style_text_font(h, heading_font_, 0);
    lv_obj_set_style_text_color(h, lv_color_hex(0xeaf1f8), 0);

    content_ = lv_obj_create(root_);
    lv_obj_set_pos(content_, kContentX, kContentY);
    lv_obj_set_size(content_, kContentW, kContentH);
    lv_obj_set_style_bg_color(content_, lv_color_hex(0x080e14), 0);
    lv_obj_set_style_bg_opa(content_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(content_, 1, 0);
    lv_obj_set_style_border_color(content_, lv_color_hex(0x172431), 0);
    lv_obj_set_style_radius(content_, 12, 0);
    lv_obj_set_style_pad_all(content_, 0, 0);
    lv_obj_set_style_text_font(content_, app_font(), 0);
    lv_obj_remove_flag(content_, LV_OBJ_FLAG_SCROLLABLE);

    status_ = label(root_, "", 24, kStatusY, 976);
    lv_obj_set_style_text_font(status_, small_font_, 0);
    lv_obj_set_style_text_color(status_, lv_color_hex(0x9aa4b2), 0);
    hint_ = label(root_, "", 24, kHintY, 976);
    lv_obj_set_style_text_font(hint_, small_font_, 0);
    lv_obj_set_style_text_color(hint_, lv_color_hex(0x5d6b7a), 0);
}

void show_sources();
void show_setup();
void begin_libraries();
void render_libraries();
void begin_items();
void render_items();
void render_detail();
void play_emby();
void begin_shares();
void render_shares();
void begin_share_edit(int index);
void render_share_edit();
void save_share_edit();
void open_share(size_t index);
void unmount_share(const smb::Share &share);
void remove_share(int index);
void begin_smb_dir(const std::string &path, const std::string &share_name);
void render_smb_files();
void play_smb_file(const std::string &name);
void work(const std::string &message, std::function<Json()> run, std::function<void(Json)> done);

// ---- 源选择 ---------------------------------------------------------------

void source_card(const std::string &title, const std::string &subtitle, int x, lv_event_cb_t cb) {
    lv_obj_t *o = lv_button_create(content_);
    lv_obj_set_pos(o, x, 90);
    lv_obj_set_size(o, 420, 260);
    lv_obj_set_style_bg_color(o, lv_color_hex(0x101b25), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(o, 1, 0);
    lv_obj_set_style_border_color(o, lv_color_hex(0x243440), 0);
    lv_obj_set_style_radius(o, 12, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_add_event_cb(o, cb, LV_EVENT_CLICKED, nullptr);

    lv_obj_t *t = label(o, title, 0, 76, 420);
    lv_obj_set_style_text_font(t, heading_font_, 0);
    lv_obj_set_style_text_color(t, accent(), 0);
    lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_t *s = label(o, subtitle, 30, 140, 360);
    lv_obj_set_style_text_font(s, small_font_, 0);
    lv_obj_set_style_text_color(s, lv_color_hex(0x9aa4b2), 0);
    lv_obj_set_style_text_align(s, LV_TEXT_ALIGN_CENTER, 0);

    buttons_.push_back(o);
}

void show_sources() {
    view_ = View::Sources;
    build_base("视频");
    source_card("Emby 服务器", "登录 Emby / Jellyfin 媒体库", 44, [](lv_event_t *) {
        field_server_ = client_.config.value("base", std::string());
        field_user_ = client_.config.value("username", std::string());
        field_pass_.clear();
        setup_type_ = client_.config.value("type", std::string("Emby"));
        if (setup_type_ != "Jellyfin") setup_type_ = "Emby";
        focus_field_ = -1;
        if (client_.ready()) begin_libraries();
        else {
            view_ = View::Setup;
            dirty_ = true;
        }
    });
    source_card("网络共享", "SMB / CIFS 共享里的视频", 516, [](lv_event_t *) { begin_shares(); });
    set_status(client_.ready() ? "已登录 " + client_.config.value("base", std::string()) + "(" +
                                     effective_type() + ")"
                               : "还没有登录过媒体库。");
    set_hint("↑↓←→ / J K 选择 · Enter 进入 · Esc 退出");
    paint_nav();
}

// ---- 登录 -----------------------------------------------------------------

void focus_to(int index) {
    focus_field_ = index;
    for (lv_obj_t *f : fields_) lv_obj_remove_state(f, LV_STATE_FOCUSED);
    if (index >= 0 && index < (int)fields_.size())
        lv_obj_add_state(fields_[(size_t)index], LV_STATE_FOCUSED);
}

void do_login() {
    if (busy_) return;
    if (field_server_.empty() || field_user_.empty()) {
        set_status("服务器地址和用户名不能为空。");
        return;
    }
    const std::string base = field_server_, user = field_user_, pw = field_pass_, type = setup_type_;
    field_pass_.clear();  // 密码不留在界面状态里
    focus_to(-1);
    work("正在连接…",
         [base, user, pw, type] {
             client_.login(base, user, pw, type);
             return client_.libraries();
         },
         [](Json j) {
             libraries_ = std::move(j);
             library_index_ = 0;
             page_ = 0;
             loading_ = false;
             view_ = View::Libraries;
             dirty_ = true;
         });
}

void show_setup() {
    view_ = View::Setup;
    build_base("视频 / 登录媒体库");

    label(content_, "类型", 24, 42, 110);
    kind_ = button(content_, "类型:" + setup_type_, 150, 32, 260, 52,
                   [](lv_event_t *) {
                       setup_type_ = setup_type_ == "Emby" ? "Jellyfin" : "Emby";
                       set_button_text(kind_, "类型:" + setup_type_);
                       lv_obj_set_style_bg_color(dot_, accent(), 0);
                       lv_obj_invalidate(root_);
                   },
                   nullptr, true);

    label(content_, "服务器地址", 24, 122, 140);
    field(content_, &field_server_, 170, 112, 780, false);
    label(content_, "用户名", 24, 202, 140);
    field(content_, &field_user_, 170, 192, 380, false);
    label(content_, "密码", 620, 202, 80);
    field(content_, &field_pass_, 700, 192, 250, true);
    field_submit_ = do_login;

    lv_obj_t *login = button(content_, "登录", 170, 286, 300, 60, [](lv_event_t *) { do_login(); });
    lv_obj_set_style_bg_color(login, accent(), 0);
    lv_obj_set_style_text_color(login, lv_color_hex(0x041008), 0);
    if (client_.ready())
        button(content_, "媒体库", 500, 286, 300, 60, [](lv_event_t *) { begin_libraries(); });

    focus_to(focus_field_);
    set_status("实体键盘直接打字。Enter 换下一个输入框,再按一次开始连接。");
    set_hint("Esc:收起输入 / 返回来源选择");
    paint_nav();
}

// ---- 媒体库 ---------------------------------------------------------------

void begin_libraries() {
    view_ = View::Libraries;
    loading_ = true;
    dirty_ = true;
    work("正在读取媒体库…", [] { return client_.libraries(); }, [](Json j) {
        libraries_ = std::move(j);
        library_index_ = 0;
        page_ = 0;
        loading_ = false;
        if (!libraries_.empty()) {
            parent_id_ = libraries_[0].value("Id", std::string());
            begin_items();
        } else {
            dirty_ = true;
        }
    });
}

void render_libraries() {
    build_base("视频 / 选择媒体库");
    if (libraries_.empty()) {
        label(content_, "这个账号下没有可用的媒体库。", 24, 32, 944);
        buttons_.clear();
    } else {
        for (size_t i = 0; i < libraries_.size(); ++i) {
            lv_obj_t *b = button(content_, libraries_[i].value("Name", std::string("媒体库")), 24,
                                 24 + int(i) * 66, 944, 56,
                                 [](lv_event_t *e) {
                                     const size_t index =
                                         (size_t)(intptr_t)lv_event_get_user_data(e);
                                     if (index >= libraries_.size()) return;
                                     library_index_ = index;
                                     parent_id_ = libraries_[index].value("Id", std::string());
                                     page_ = 0;
                                     begin_items();
                                 },
                                 (void *)(intptr_t)i);
            if (i == library_index_) lv_obj_set_style_border_color(b, accent(), 0);
        }
    }
    set_status("共 " + std::to_string(libraries_.size()) + " 个媒体库。");
    set_hint("↑↓ / J K 选择 · Enter 进入 · Esc 返回");
    paint_nav();
}

// ---- 影片列表 -------------------------------------------------------------

void begin_items() {
    view_ = View::Items;
    loading_ = true;
    dirty_ = true;
    const std::string parent = parent_id_;
    const int offset = page_ * kPageSize;
    work("正在读取影片与封面…",
         [parent, offset] {
             auto j = client_.items(parent, offset, kPageSize);
             auto &items = j["Items"];
             for (auto &item : items) {
                 try {
                     item["Poster"] = client_.poster(item.at("Id").get<std::string>());
                 } catch (...) {
                 }
             }
             return j;
         },
         [](Json j) {
             rows_ = j.value("Items", Json::array());
             total_items_ = j.value("TotalRecordCount", (int)rows_.size());
             item_index_ = 0;
             loading_ = false;
             dirty_ = true;
         });
}

int page_count() {
    if (total_items_ <= 0) return 1;
    return std::max(1, (total_items_ + kPageSize - 1) / kPageSize);
}

void render_items() {
    const std::string library =
        library_index_ < libraries_.size() ? libraries_[library_index_].value("Name", std::string("影片"))
                                          : std::string("影片");
    build_base("视频 / " + library);

    if (loading_) {
        label(content_, "正在读取…", 380, 250, 240);
        set_status("请稍候。");
        set_hint("");
        return;
    }

    // 左栏:媒体库,供触摸直接切(键盘用 W/S)。
    for (size_t i = 0; i < libraries_.size(); ++i) {
        lv_obj_t *b = button(content_, libraries_[i].value("Name", std::string("库")), 12,
                             12 + int(i) * 56, 196, 48,
                             [](lv_event_t *e) {
                                 const size_t index = (size_t)(intptr_t)lv_event_get_user_data(e);
                                 if (index >= libraries_.size() || index == library_index_) return;
                                 library_index_ = index;
                                 parent_id_ = libraries_[index].value("Id", std::string());
                                 page_ = 0;
                                 begin_items();
                             },
                             (void *)(intptr_t)i, false);
        lv_obj_set_style_text_font(b, small_font_, 0);
        if (i == library_index_) lv_obj_set_style_border_color(b, accent(), 0);
    }

    lv_obj_t *area = lv_obj_create(content_);
    lv_obj_remove_style_all(area);
    lv_obj_set_pos(area, kBrowseX, kBrowseY);
    lv_obj_set_size(area, kBrowseW, kBrowseH);
    lv_obj_remove_flag(area, LV_OBJ_FLAG_SCROLLABLE);

    for (size_t i = 0; i < rows_.size(); ++i) {
        const int column = int(i) % kColumns, row = int(i) / kColumns;
        lv_obj_t *card = button(area, "", column * kCardPitchX, row * kCardPitchY, kCardW, kCardH,
                                [](lv_event_t *e) {
                                    item_index_ = (size_t)(intptr_t)lv_event_get_user_data(e);
                                    view_ = View::Detail;
                                    dirty_ = true;
                                },
                                (void *)(intptr_t)i);
        lv_obj_set_style_bg_color(card, lv_color_hex(0x0a1119), 0);
        lv_obj_set_style_pad_all(card, 0, 0);
        if (i == item_index_) lv_obj_set_style_border_color(card, accent(), 0);

        const std::string poster = rows_[i].value("Poster", std::string());
        if (!poster.empty()) {
            lv_obj_t *image = lv_image_create(card);
            lv_image_set_src(image, ("A:" + poster).c_str());
            lv_obj_set_pos(image, (kCardW - kPosterW) / 2, 2);
            lv_obj_set_size(image, kPosterW, kPosterH);
            lv_image_set_inner_align(image, LV_IMAGE_ALIGN_STRETCH);
            lv_obj_remove_flag(image, LV_OBJ_FLAG_CLICKABLE);
        } else {
            lv_obj_t *placeholder = label(card, LV_SYMBOL_VIDEO, (kCardW - 40) / 2, 70, 40);
            lv_obj_set_style_text_color(placeholder, accent(), 0);
        }
        lv_obj_t *name = label(card, rows_[i].value("Name", std::string("影片")), 8, 198, kCardW - 16);
        lv_obj_set_style_text_font(name, small_font_, 0);
        std::string meta = rows_[i].contains("ProductionYear") && rows_[i]["ProductionYear"].is_number()
                               ? std::to_string(rows_[i]["ProductionYear"].get<int>())
                               : rows_[i].value("SeriesName", std::string());
        lv_obj_t *info = label(card, meta, 8, 218, kCardW - 16);
        lv_obj_set_style_text_font(info, small_font_, 0);
        lv_obj_set_style_text_color(info, lv_color_hex(0x8b98a8), 0);
    }
    if (rows_.empty()) label(area, "这个库里还没有影片。", 0, 240, kBrowseW);

    const int pages = page_count();
    if (page_ > 0)
        button(area, "上一页", 0, 494, 200, 44, [](lv_event_t *) {
            if (page_ > 0) {
                --page_;
                begin_items();
            }
        });
    lv_obj_t *num = label(area, std::to_string(page_ + 1) + " / " + std::to_string(pages), 260, 502, 240);
    lv_obj_set_style_text_align(num, LV_TEXT_ALIGN_CENTER, 0);
    if (page_ + 1 < pages)
        button(area, "下一页", 560, 494, 200, 44, [](lv_event_t *) {
            if (page_ + 1 < page_count()) {
                ++page_;
                begin_items();
            }
        });

    set_status(rows_.empty() ? "没有影片。" : "共 " + std::to_string(total_items_) + " 部影片。");
    set_hint("↑↓←→ / J K 选择 · PgUp PgDn 翻页 · Enter 详情 · Esc 返回");
    paint_nav();
}

// ---- 详情 -----------------------------------------------------------------

void render_detail() {
    if (item_index_ >= rows_.size()) {
        view_ = View::Items;
        dirty_ = true;
        return;
    }
    const Json item = rows_[item_index_];
    title_ = item.value("Name", std::string("影片"));
    build_base("视频 / " + title_);

    const std::string poster = item.value("Poster", std::string());
    if (!poster.empty()) {
        lv_obj_t *image = lv_image_create(content_);
        lv_image_set_src(image, ("A:" + poster).c_str());
        lv_obj_set_pos(image, 20, 20);
        lv_obj_set_size(image, 190, 264);
        lv_image_set_inner_align(image, LV_IMAGE_ALIGN_STRETCH);
    }

    lv_obj_t *heading = label(content_, title_, 230, 18, 730);
    lv_obj_set_style_text_font(heading, heading_font_, 0);

    std::string meta;
    if (item.contains("ProductionYear") && item["ProductionYear"].is_number())
        meta += std::to_string(item["ProductionYear"].get<int>());
    if (item.contains("RunTimeTicks") && item["RunTimeTicks"].is_number()) {
        if (!meta.empty()) meta += "  ·  ";
        meta += clock_text(item["RunTimeTicks"].get<int64_t>());
    }
    const std::string series = item.value("SeriesName", std::string());
    if (!series.empty()) {
        if (!meta.empty()) meta += "  ·  ";
        meta += series;
    }
    lv_obj_t *meta_label = label(content_, meta, 230, 66, 730);
    lv_obj_set_style_text_font(meta_label, small_font_, 0);
    lv_obj_set_style_text_color(meta_label, lv_color_hex(0x8b98a8), 0);

    lv_obj_t *overview = label(content_, item.value("Overview", std::string()), 230, 106, 730);
    lv_obj_set_height(overview, 370);
    lv_obj_set_style_text_font(overview, small_font_, 0);
    lv_obj_set_style_text_color(overview, lv_color_hex(0xa6b5c4), 0);

    lv_obj_t *play = button(content_, "播放", 230, 496, 280, 56, [](lv_event_t *) { play_emby(); });
    lv_obj_set_style_bg_color(play, accent(), 0);
    lv_obj_set_style_text_color(play, lv_color_hex(0x041008), 0);
    button(content_, "返回", 530, 496, 280, 56, [](lv_event_t *) {
        view_ = View::Items;
        dirty_ = true;
    });

    set_status("转码播放,字幕在本地叠加(F 切填满/完整 · S 选字幕)。");
    set_hint("Enter 播放 · Esc 返回列表");
    paint_nav();
}

void play_emby() {
    if (busy_ || item_index_ >= rows_.size()) return;
    const std::string id = rows_[item_index_].value("Id", std::string());
    if (id.empty()) {
        set_status("这条记录没有 Id,打不开。");
        return;
    }
    StreamOptions options;
    options.subtitle = -1;  // 字幕本地叠加,不要服务端烧的
    auto next = std::make_shared<Playback>();
    work("正在准备播放…", [id, options, next] {
        *next = client_.playback(id, 0, options);
        return Json::object();
    }, [next](Json) {
        play_req_ = ui_player::Request{};
        play_req_.client = &client_;
        play_req_.playback = *next;
        play_req_.title = title_;
        play_req_.width_fill = true;
        play_pending_ = true;
    });
}

// ---- 网络共享(SMB)--------------------------------------------------------

void begin_shares() {
    view_ = View::Shares;
    shares_ = smb::load();
    if (share_index_ >= shares_.size()) share_index_ = shares_.empty() ? 0 : shares_.size() - 1;
    dirty_ = true;
}

void render_shares() {
    build_base("视频 / 网络共享");
    allow_scroll();
    const size_t count = shares_.size();
    if (share_index_ >= count) share_index_ = count ? count - 1 : 0;

    if (count == 0)
        label(content_, "还没有共享。用下面的「新增共享」填主机、共享名和账号。", 24, 32, 944);

    for (size_t i = 0; i < count; ++i) {
        const smb::Share &share = shares_[i];
        // mounted() 读 /proc/mounts;没挂过就是普通的空目录,判得快。
        const bool up = smb::mounted(smb::mount_point(share));
        std::string text = share_label(share);
        text += "    " + share.host + "/" + share.share;
        if (up) text += "    [已挂载]";
        lv_obj_t *b = button(content_, text, 24, 20 + int(i) * 66, 944, 56,
                             [](lv_event_t *e) {
                                 open_share((size_t)(intptr_t)lv_event_get_user_data(e));
                             },
                             (void *)(intptr_t)i);
        if (i == share_index_) lv_obj_set_style_border_color(b, accent(), 0);
    }

    // 一个都没有时那行提示占着 y=32,按钮行得让开它。
    const int y = count ? 20 + int(count) * 66 + 16 : 110;
    const bool has = count > 0;
    button(content_, "新增共享", 24, y, 220, 52, [](lv_event_t *) { begin_share_edit(-1); });
    button(content_, "编辑", 258, y, 180, 52,
           [](lv_event_t *) { if (!shares_.empty()) begin_share_edit((int)share_index_); },
           nullptr, has);
    button(content_, "卸载", 452, y, 180, 52,
           [](lv_event_t *) { if (!shares_.empty()) unmount_share(shares_[share_index_]); },
           nullptr, has);
    button(content_, "删除", 646, y, 180, 52,
           [](lv_event_t *) { if (!shares_.empty()) remove_share((int)share_index_); },
           nullptr, has);

    if (has) button_index_ = share_index_;  // 高亮跟着当前共享,不跟着末尾的按钮
    set_status(count ? "共 " + std::to_string(count) + " 个共享。" : "还没有共享。");
    set_hint("Enter 打开(没挂就先挂)· Esc 返回来源选择");
    paint_nav();
}

void begin_share_edit(int index) {
    edit_index_ = index;
    if (index >= 0 && index < (int)shares_.size()) {
        const smb::Share &share = shares_[(size_t)index];
        edit_name_ = share.name;
        edit_host_ = share.host;
        edit_share_ = share.share;
        edit_user_ = share.user;
        edit_pass_ = share.pass;
        edit_domain_ = share.domain;
        edit_vers_ = share.vers;
    } else {
        edit_name_.clear();
        edit_host_.clear();
        edit_share_.clear();
        edit_user_.clear();
        edit_pass_.clear();
        edit_domain_.clear();
        edit_vers_.clear();
    }
    version_index_ = version_index(edit_vers_);
    focus_field_ = -1;
    view_ = View::ShareEdit;
    dirty_ = true;
}

void render_share_edit() {
    build_base(edit_index_ >= 0 ? "视频 / 编辑共享" : "视频 / 新增共享");

    label(content_, "名称", 24, 32, 110);
    field(content_, &edit_name_, 150, 22, 800, false);

    label(content_, "主机", 24, 104, 110);
    field(content_, &edit_host_, 150, 94, 470, false);
    label(content_, "共享名", 640, 104, 90);
    field(content_, &edit_share_, 740, 94, 210, false);

    label(content_, "用户名", 24, 176, 110);
    field(content_, &edit_user_, 150, 166, 470, false);
    label(content_, "密码", 640, 176, 90);
    field(content_, &edit_pass_, 740, 166, 210, true);

    label(content_, "域", 24, 248, 110);
    field(content_, &edit_domain_, 150, 238, 470, false);
    kind_ = button(content_, "版本:" + std::string(kVersLabels[version_index_]), 740, 238, 210, 52,
                   [](lv_event_t *) {
                       version_index_ = (version_index_ + 1) % kVersionCount;
                       edit_vers_ = kVersValues[version_index_];
                       set_button_text(kind_, "版本:" + std::string(kVersLabels[version_index_]));
                   },
                   nullptr, true);

    field_submit_ = save_share_edit;
    lv_obj_t *save = button(content_, "保存", 150, 320, 300, 60,
                            [](lv_event_t *) { save_share_edit(); });
    lv_obj_set_style_bg_color(save, accent(), 0);
    lv_obj_set_style_text_color(save, lv_color_hex(0x041008), 0);
    button(content_, "取消", 470, 320, 300, 60, [](lv_event_t *) {
        edit_pass_.clear();
        view_ = View::Shares;
        dirty_ = true;
    });

    focus_to(focus_field_);
    set_status("实体键盘打字。Enter 换下一个输入框,最后一个再按一次保存。");
    set_hint("Esc 收起输入 / 返回 · 版本留「自动」通常就行(老 NAS 才要 1.0)");
    paint_nav();
}

void save_share_edit() {
    smb::Share share;
    share.name = trim_copy(edit_name_);
    share.host = trim_copy(edit_host_);
    share.share = trim_copy(edit_share_);
    share.user = trim_copy(edit_user_);
    share.domain = trim_copy(edit_domain_);
    share.pass = edit_pass_;  // 密码不 trim
    share.vers = edit_vers_;

    std::string error;
    if (!smb::validate(share, &error)) {
        set_status(error);
        return;
    }
    if (edit_index_ >= 0 && edit_index_ < (int)shares_.size())
        shares_[(size_t)edit_index_] = share;
    else
        shares_.push_back(share);
    if (!smb::save(shares_)) {
        set_status("配置写盘失败:家目录不可写?");
        return;
    }
    share_index_ = edit_index_ >= 0 ? (size_t)edit_index_ : shares_.size() - 1;
    edit_pass_.clear();
    focus_to(-1);
    view_ = View::Shares;
    dirty_ = true;
}

void open_share(size_t index) {
    if (index >= shares_.size()) return;
    share_index_ = index;
    const smb::Share share = shares_[index];
    smb_root_ = smb::mount_point(share);
    smb_share_name_ = share_label(share);
    if (smb::mounted(smb_root_)) {  // 已经挂着就直接进去,不白起一次 sudo
        begin_smb_dir(smb_root_, smb_share_name_);
        return;
    }
    if (!smb::helper_installed()) {
        set_status("挂载助手没装:先在设备上跑 scripts/install-smb-root.sh(要 root)。");
        return;
    }
    if (busy_) return;
    const std::string point = smb_root_;
    // mount() 会阻塞(含 45s 超时),必须走后台线程,否则界面冻住。
    work("正在挂载 " + smb_share_name_ + " …",
         [share, point] {
             std::string why;
             if (!smb::mount(share, &why)) throw std::runtime_error(why);
             return Json::object();
         },
         [point](Json) { begin_smb_dir(point, smb_share_name_); });
}

void unmount_share(const smb::Share &share) {
    if (busy_) return;
    const std::string point = smb::mount_point(share);
    if (!smb::mounted(point)) {
        set_status("这个共享本来就没挂载。");
        return;
    }
    work("正在卸载…",
         [point] {
             std::string why;
             if (!smb::unmount(point, &why)) throw std::runtime_error(why);
             return Json::object();
         },
         [](Json) { dirty_ = true; });  // 重画一遍,状态就变回「未挂载」
}

void remove_share(int index) {
    if (index < 0 || index >= (int)shares_.size()) return;
    // 还挂着的先别删:配置一没,这个挂载点在界面上就再也够不着了(只能手动 umount)。
    if (smb::mounted(smb::mount_point(shares_[(size_t)index]))) {
        set_status("这个共享还挂着,先点「卸载」再删。");
        return;
    }
    shares_.erase(shares_.begin() + index);
    if (!smb::save(shares_)) set_status("配置写盘失败:家目录不可写?");
    if (share_index_ >= shares_.size()) share_index_ = shares_.empty() ? 0 : shares_.size() - 1;
    edit_index_ = -1;
    dirty_ = true;
}

// 目录项太多就别全画成控件了 —— 一个几千项的目录能拖住主线程。上限内正常显示,
// 超了在状态栏说清楚,不假装没看见。
constexpr size_t kMaxSmbRows = 500;

void begin_smb_dir(const std::string &path, const std::string &share_name) {
    if (!share_name.empty()) smb_share_name_ = share_name;
    smb_path_ = path;
    view_ = View::SmbFiles;
    dirty_ = true;
    if (busy_) return;
    // list_dir 在断线的共享上会卡住,所以也走后台。
    work("正在读取目录…",
         [path] {
             Json list = Json::array();
             for (const smb::Entry &entry : smb::list_dir(path))
                 list.push_back(Json{{"name", entry.name}, {"dir", entry.directory}});
             return list;
         },
         [](Json j) {
             smb_entries_.clear();
             for (const Json &item : j) {
                 smb::Entry entry;
                 entry.name = item.value("name", std::string());
                 entry.directory = item.value("dir", false);
                 smb_entries_.push_back(std::move(entry));
             }
             dirty_ = true;
         });
}

void render_smb_files() {
    build_base("视频 / " + smb_share_name_);
    allow_scroll();
    if (busy_) {
        label(content_, "正在读取…", 380, 250, 240);
        set_status("请稍候。");
        set_hint("");
        return;
    }

    const bool can_go_up = smb_path_.size() > smb_root_.size();
    const int top = can_go_up ? 84 : 16;
    if (can_go_up) {
        button(content_, ".. 上一级", 24, 16, 220, 52, [](lv_event_t *) {
            const size_t slash = smb_path_.find_last_of('/');
            if (slash != std::string::npos) begin_smb_dir(smb_path_.substr(0, slash), "");
        });
    }

    const size_t shown = std::min(smb_entries_.size(), kMaxSmbRows);
    for (size_t i = 0; i < shown; ++i) {
        const smb::Entry &entry = smb_entries_[i];
        lv_obj_t *b = button(content_, (entry.directory ? "[目录] " : "        ") + entry.name, 24,
                             top + int(i) * 60, 944, 52,
                             [](lv_event_t *e) {
                                 const size_t index = (size_t)(intptr_t)lv_event_get_user_data(e);
                                 if (index >= smb_entries_.size()) return;
                                 const smb::Entry &target = smb_entries_[index];
                                 if (target.directory)
                                     begin_smb_dir(smb_path_ + "/" + target.name, "");
                                 else
                                     play_smb_file(target.name);
                             },
                             (void *)(intptr_t)i);
        if (entry.directory) lv_obj_set_style_text_color(b, lv_color_hex(0x9ad1ff), 0);
    }
    if (smb_entries_.empty())
        label(content_, "这个目录里没有可播的视频,也没有子目录。", 24, top, 944);

    std::string status = "共 " + std::to_string(smb_entries_.size()) + " 项 · " + smb_path_;
    if (smb_entries_.size() > kMaxSmbRows)
        status += "(只显示前 " + std::to_string(kMaxSmbRows) + " 项)";
    set_status(status);
    set_hint("↑↓ / J K 选择 · Enter 进入目录 / 播放 · Esc 上一级");
    paint_nav();
}

// 本地文件的同名字幕(.vtt/.srt)由 player 那边找;找不到就是空串,等于没字幕。
void play_smb_file(const std::string &name) {
    const std::string path = smb_path_ + "/" + name;
    play_local(path, name, local_subtitle(path));
}

void render_view() {
    switch (view_) {
        case View::Sources: show_sources(); break;
        case View::Setup: show_setup(); break;
        case View::Libraries: render_libraries(); break;
        case View::Items: render_items(); break;
        case View::Detail: render_detail(); break;
        case View::Shares: render_shares(); break;
        case View::ShareEdit: render_share_edit(); break;
        case View::SmbFiles: render_smb_files(); break;
    }
}

// ---- 异步 -----------------------------------------------------------------

void work(const std::string &message, std::function<Json()> run, std::function<void(Json)> done) {
    if (busy_) return;
    busy_ = true;
    set_status(message);
    done_ = std::move(done);
    job_ = std::async(std::launch::async, [run] {
        try {
            return Json{{"ok", true}, {"result", run()}};
        } catch (std::exception &e) {
            return Json{{"ok", false}, {"error", e.what()}};
        }
    });
}

void reap_job() {
    if (!busy_ || !job_.valid()) return;
    if (job_.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) return;
    auto r = job_.get();
    busy_ = false;
    auto done = std::move(done_);
    done_ = {};
    if (r.value("ok", false)) {
        if (done) done(r.value("result", Json::object()));
    } else {
        set_status("出错:" + r.value("error", std::string("未知错误")));
    }
}

}  // namespace

// ---- 对外 -----------------------------------------------------------------

void open(lv_obj_t *parent) {
    close();
    init_fonts();
    client_.load();
    root_ = lv_obj_create(parent);
    lv_obj_set_pos(root_, 0, 0);
    lv_obj_set_size(root_, LV_PCT(100), LV_PCT(100));
    lv_obj_remove_flag(root_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(root_, lv_color_hex(0x04070b), 0);
    lv_obj_set_style_bg_opa(root_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(root_, 0, 0);
    lv_obj_set_style_radius(root_, 0, 0);
    lv_obj_set_style_pad_all(root_, 0, 0);
    lv_obj_set_style_text_color(root_, lv_color_hex(0xeaf1f8), 0);
    setup_type_ = client_.config.value("type", std::string("Emby"));
    if (setup_type_ != "Jellyfin") setup_type_ = "Emby";
    field_server_ = client_.config.value("base", std::string());
    field_user_ = client_.config.value("username", std::string());
    field_pass_.clear();
    view_ = View::Sources;
    loading_ = false;
    dirty_ = true;
    tick();
}

void close() {
    if (job_.valid()) {
        c1::cancel_requests();
        job_.wait();  // 等它收尾:MediaClient 不是线程安全的,不能留着它在后台跑
        job_ = {};
    }
    busy_ = false;
    done_ = {};
    play_pending_ = false;
    play_req_ = {};
    if (root_) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    content_ = status_ = hint_ = dot_ = kind_ = nullptr;
    fields_.clear();
    field_values_.clear();
    field_submit_ = {};
    focus_field_ = -1;
    buttons_.clear();
    button_index_ = 0;
    libraries_ = Json::array();
    rows_ = Json::array();
    shares_.clear();
    share_index_ = 0;
    smb_entries_.clear();
    smb_path_.clear();
    smb_root_.clear();
    smb_share_name_.clear();
    edit_index_ = -1;
    edit_pass_.clear();
    view_ = View::Sources;
}

bool active() { return root_ != nullptr; }

bool voice_ready() { return focus_field_ >= 0 && (size_t)focus_field_ < fields_.size(); }

void tick() {
    if (!root_) return;
    reap_job();

    // 听写:只有输入框聚焦时才可能发生(app_ui_voice_hold_begin 先问过 voice_ready)。
    // 界面上正文字符串(field_values_)才是权威,textarea 只是它的显示 —— 所以插完要把
    // widget 回读进字符串,否则下一次按键 refresh() 会拿旧字符串把识别结果盖掉。
    static int voice_bar = 0;  // 0=没占用 1=录音/识别中 2=错误留字
    static uint32_t voice_bar_until = 0;
    static std::string voice_bar_saved;  // 占用前状态栏那一行,退出时还回去
    std::string verr;
    lv_obj_t *vwidget = nullptr;
    std::string *vvalue = nullptr;
    if (focus_field_ >= 0) {
        const size_t i = (size_t)focus_field_;
        if (i < fields_.size()) vwidget = fields_[i];
        if (i < field_values_.size()) vvalue = field_values_[i];
    }
    if (voice_hold_poll(vwidget, verr) && vwidget && vvalue)
        *vvalue = lv_textarea_get_text(vwidget);

    std::string voice_bar_text;
    if (!verr.empty()) {
        if (voice_bar == 0) voice_bar_saved = status_ ? lv_label_get_text(status_) : "";
        voice_bar = 2;
        voice_bar_until = lv_tick_get() + 3000;
        voice_bar_text = verr;
    } else if (voice_active()) {
        if (voice_bar == 0) voice_bar_saved = status_ ? lv_label_get_text(status_) : "";
        voice_bar = 1;
        voice_bar_text = voice_status_text();
    } else if (voice_bar == 1) {
        voice_bar = 0;
        voice_bar_text = voice_bar_saved;
    } else if (voice_bar == 2 && (int32_t)(lv_tick_get() - voice_bar_until) >= 0) {
        voice_bar = 0;
        voice_bar_text = voice_bar_saved;
    }
    if (!voice_bar_text.empty()) set_status(voice_bar_text);

    if (dirty_) {
        dirty_ = false;
        render_view();
    }
}

bool at_root() { return view_ == View::Sources; }

bool take_play(ui_player::Request *out) {
    if (!play_pending_) return false;
    if (out) *out = std::move(play_req_);
    play_req_ = {};
    play_pending_ = false;
    return true;
}

void resume() {
    if (!root_) return;
    dirty_ = true;
}

void play_local(const std::string &path, const std::string &title,
                const std::string &subtitle_text) {
    play_req_ = ui_player::Request{};
    play_req_.source.url = path;
    play_req_.source.local = true;
    play_req_.title = title.empty() ? path : title;
    play_req_.subtitle_text = subtitle_text;
    play_pending_ = true;
}

bool handle_key(int key) {
    if (!root_) return false;
    if (key == KEY_POWER) return true;  // app 里不做电源菜单
    if (key == KEY_BACK_TO_LAUNCHER) return false;
    if (key == KEY_VOLUME_UP || key == KEY_VOLUME_DOWN || key == KEY_BACKLIGHT_UP ||
        key == KEY_BACKLIGHT_DOWN)
        return false;  // 全局音量/背光,别吃

    if (busy_) return true;  // 有请求在飞:全吞,别按键排队

    // 输入框聚焦时:可打印字符进输入框,Enter 走下一个,Backspace 退格,Esc 收起。
    // **这一段必须在大写归一之前** —— 输入层送来的 shift+字母就是大写,而密码区分大小写,
    // 先折成小写等于把密码改掉了。
    if (focus_field_ >= 0) {
        const size_t index = (size_t)focus_field_;
        std::string *target = index < field_values_.size() ? field_values_[index] : nullptr;
        lv_obj_t *widget = index < fields_.size() ? fields_[index] : nullptr;
        if (!target) {
            focus_to(-1);
            return true;
        }
        auto refresh = [&] {
            if (widget) {
                lv_textarea_set_text(widget, target->c_str());
                lv_textarea_set_cursor_pos(widget, LV_TEXTAREA_CURSOR_LAST);
            }
        };
        if (key == kEnter || key == kEnter2) {
            const int next = focus_field_ + 1;
            if (next < (int)fields_.size()) {
                focus_to(next);
            } else {
                focus_to(-1);
                if (field_submit_) field_submit_();  // 最后一个输入框上再按一次 = 提交
            }
            return true;
        }
        if (key == kEsc) {
            focus_to(-1);
            return true;
        }
        if (key == 8 || key == 127) {  // Backspace
            if (!target->empty()) target->pop_back();
            refresh();
            return true;
        }
        if (key >= 32 && key < 127) {
            target->push_back((char)key);
            refresh();
            return true;
        }
        return true;
    }

    if (key >= 'A' && key <= 'Z') key += 'a' - 'A';  // 导航 / 快捷键按小写认

    if (key == kEsc) {
        if (view_ == View::Detail) {
            view_ = View::Items;
            dirty_ = true;
            return true;
        }
        if (view_ == View::ShareEdit) {
            edit_pass_.clear();
            view_ = View::Shares;
            dirty_ = true;
            return true;
        }
        if (view_ == View::SmbFiles) {
            if (smb_path_.size() > smb_root_.size()) {  // 先逐级往上,到共享根才回列表
                const size_t slash = smb_path_.find_last_of('/');
                if (slash != std::string::npos) begin_smb_dir(smb_path_.substr(0, slash), "");
                return true;
            }
            view_ = View::Shares;
            dirty_ = true;
            return true;
        }
        if (view_ == View::Shares || view_ == View::Items || view_ == View::Libraries ||
            view_ == View::Setup) {
            view_ = View::Sources;
            dirty_ = true;
            return true;
        }
        return false;  // 已经在源选择页:交给 app 退出
    }

    // 影片列表里 W/S 换库、PgUp/PgDn 翻页(上游是 A/D 翻页、W/S 换库)。
    if (view_ == View::Items && !loading_) {
        if ((key == 'w' || key == 's') && !libraries_.empty()) {
            const size_t count = libraries_.size();
            library_index_ = (library_index_ + count + (key == 's' ? 1 : count - 1)) % count;
            parent_id_ = libraries_[library_index_].value("Id", std::string());
            page_ = 0;
            begin_items();
            return true;
        }
        if (key == KEY_PAGE_DOWN || key == 'd') {
            if (page_ + 1 < page_count()) {
                ++page_;
                begin_items();
            }
            return true;
        }
        if (key == KEY_PAGE_UP || key == 'a') {
            if (page_ > 0) {
                --page_;
                begin_items();
            }
            return true;
        }
    }

    // Setup 上没聚焦输入框时,Enter 从「登录」开始。
    if (view_ == View::Setup && (key == kEnter || key == kEnter2)) {
        do_login();
        return true;
    }

    const int forward = (key == KEY_DOWN || key == KEY_RIGHT || key == 'j') ? 1
                        : (key == KEY_UP || key == KEY_LEFT || key == 'k') ? -1
                                                                          : 0;
    if (buttons_.empty()) return true;
    if (key == kEnter || key == kEnter2 || key == ' ') {
        if (button_index_ < buttons_.size() && lv_obj_is_valid(buttons_[button_index_]))
            lv_obj_send_event(buttons_[button_index_], LV_EVENT_CLICKED, nullptr);
        return true;
    }
    if (forward) {
        button_index_ = (button_index_ + buttons_.size() + (forward > 0 ? 1 : buttons_.size() - 1)) %
                        buttons_.size();
        paint_nav();
        if (lv_obj_is_valid(buttons_[button_index_]))
            lv_obj_scroll_to_view(buttons_[button_index_], LV_ANIM_OFF);
    }
    return true;
}

void tap(int x, int y, lv_obj_t *obj) {
    (void)x;
    (void)y;
    if (!root_) return;
    if (busy_) return;

    // 点输入框 = 聚焦它。obj 可能是 textarea 本身,也可能是它内部的标签,所以往上找。
    for (lv_obj_t *node = obj; node && node != root_; node = lv_obj_get_parent(node)) {
        for (size_t i = 0; i < fields_.size(); ++i) {
            if (fields_[i] && node == fields_[i]) {
                focus_to((int)i);
                return;
            }
        }
    }
    if (focus_field_ >= 0) focus_to(-1);
}

}  // namespace ui_browse
