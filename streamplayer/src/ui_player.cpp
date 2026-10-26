// 播放视图:画面(VideoLayer)+ 控制条 + 字幕面板。
//
// 与上游(C1 Max)的差别都在「谁负责合成」和「谁在放」上:上游是自有 fb 双页 PAN
// 合成 + MPlayer slave 协议;这里是 LVGL 的 lv_image 叠层 + 外部 ffmpeg 子进程
// (Player)。控制条的摆位、按钮集合、自动隐藏、字幕面板的交互都照上游那套走,
// 只是从 800x340 重新排到 1024x768。
#include "ui_player.h"

#include "app.h"
#include "font_manager.h"
#include "frame_watchdog.h"
#include "key_codes.h"
#include "subtitle_stream.h"
#include "video_layer.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace {

constexpr int kTopHeight = 56;            // 顶栏(标题 + 收起)
constexpr int kBarHeight = 180;           // 底栏(进度 + 按钮)
constexpr uint32_t kAutoHideMs = 5000;    // 控制条多久自己藏起来
constexpr uint32_t kReportMs = 10000;     // 向服务器上报进度的间隔
constexpr uint32_t kStartTimeoutMs = 60000;  // 起播后多久还没出画就当失败
constexpr int64_t kSeekSlack = 10000000;  // 离结尾 1s 就不许再往后跳
constexpr int kSubtitleMin = 24, kSubtitleMax = 44;

// ---- 视图状态 --------------------------------------------------------------
ui_player::Request request_;
bool opened_ = false;
bool finished_ = false;
bool failed_ = false;
bool started_ = false;
std::string error_text_;
std::string status_text_;

lv_obj_t *root_ = nullptr;
lv_obj_t *top_ = nullptr, *bar_ = nullptr, *panel_ = nullptr, *error_panel_ = nullptr;
lv_obj_t *progress_ = nullptr, *time_label_ = nullptr, *state_label_ = nullptr;
lv_obj_t *play_button_ = nullptr, *fit_button_ = nullptr, *sub_button_ = nullptr;
std::vector<lv_obj_t *> panel_buttons_;
size_t panel_index_ = 0;

VideoLayer video_;
Player player_;
FrameWatchdog watchdog_;

bool controls_visible_ = true;
uint32_t controls_touched_ = 0, last_controls_ = 0;
bool dragging_ = false;

int64_t position_ = 0, duration_ = 0;
bool have_time_ = false, reported_ = false;
bool paused_ = false, pause_on_start_ = false;
int64_t seek_target_ = -1;
uint32_t start_ms_ = 0, last_report_ = 0;

int volume_ = 100, unmute_volume_ = 100;

// 字幕
std::unique_ptr<SubtitleStream> stream_;          // Emby:按窗口从服务器拉
std::shared_ptr<const subtitles::Window> local_;  // 本地:整份 VTT 一次解析完
int subtitle_track_ = -1, subtitle_size_ = 32, rendered_size_ = 0;
std::string subtitle_error_, render_error_;
bool subtitle_loading_ = false;
const lv_font_t *subtitle_font_ = nullptr;
int subtitle_font_size_ = 0;
std::shared_ptr<const subtitles::Window> caption_window_;
const subtitles::Cue *caption_cue_ = nullptr;
std::string caption_text_;

// 后台网络任务。一次只跑一个(MediaClient 在同一个 origin 上本来就是串行的),所以用
// 一个通道 + busy 闸门,和上游的 work()/job 一个套路。
std::future<std::string> job_;
std::function<void()> completed_;
bool busy_ = false, job_seek_ = false;
std::shared_ptr<Playback> seek_next_;
bool seeking_ = false, session_done_ = false;
std::vector<std::future<void>> jobs_;

// ---- 前向声明(控制条那批回调要用)-------------------------------------------
void update_controls();
void show_controls(bool visible);
void hide_caption();
void fail(const std::string &message);
void start_stream();
void poll_subtitles();
void close_subtitles();
void show_subtitles();
void select_subtitle(int index);
void seek_to(int64_t target);
void seek_by(int seconds);
void toggle_pause();
void toggle_mute();
void toggle_fit();
void volume_change(int delta);
void stop_now();

bool is_jellyfin() {
    return request_.client &&
           request_.client->config.value("type", std::string()) == "Jellyfin";
}

lv_color_t accent() { return lv_color_hex(is_jellyfin() ? 0x00a4dc : 0x52b54b); }

const lv_font_t *small_font() {
    const int size = std::max(14, g_fonts.current_size() - 6);
    const std::string path =
        g_fonts.current_path().empty() ? g_fonts.default_font_path() : g_fonts.current_path();
    lv_font_t *font = g_fonts.load_styled(path, size, FontStyle::Normal);
    return font ? font : app_font();
}

std::string clock_text(int64_t ticks) {
    const long long seconds = (long long)std::max<int64_t>(0, ticks / 10000000);
    char buffer[40];
    if(seconds >= 3600)
        std::snprintf(buffer, sizeof buffer, "%lld:%02lld:%02lld", seconds / 3600,
                      seconds / 60 % 60, seconds % 60);
    else
        std::snprintf(buffer, sizeof buffer, "%02lld:%02lld", seconds / 60, seconds % 60);
    return buffer;
}

uint32_t now_ms() { return uint32_t(lv_tick_get()); }

void touch_controls() { controls_touched_ = now_ms(); }

void reap_jobs() {
    jobs_.erase(std::remove_if(jobs_.begin(), jobs_.end(),
                               [](std::future<void> &f) {
                                   return f.wait_for(std::chrono::milliseconds(0)) ==
                                          std::future_status::ready;
                               }),
                jobs_.end());
}

// 服务器侧的收尾:告知「停了」+ 掐掉转码会话。走后台线程,close() 不等它 —— 但
// std::async 的 future 留在 jobs_ 里,进程退出时析构会自己等,所以不会悬空。
void finish_session() {
    if(!request_.client || session_done_ || !started_) return;
    session_done_ = true;
    MediaClient *client = request_.client;
    const Playback playback = request_.playback;
    const int64_t ticks = position_;
    const bool move = reported_ || have_time_;
    jobs_.push_back(std::async(std::launch::async, [client, playback, ticks, move]() {
        try {
            if(move) client->report(playback, "Stopped", ticks);
        } catch(...) {
        }
        try {
            client->stop_transcode(playback);
        } catch(...) {
        }
    }));
}

bool work(std::function<void()> run, std::function<void()> done, bool is_seek) {
    if(busy_ || job_.valid()) return false;
    busy_ = true;
    job_seek_ = is_seek;
    completed_ = std::move(done);
    job_ = std::async(std::launch::async, [run = std::move(run)]() -> std::string {
        try {
            run();
            return {};
        } catch(const std::exception &e) {
            return e.what();
        } catch(...) {
            return "操作失败";
        }
    });
    return true;
}

// ---- 控制条 ----------------------------------------------------------------
lv_obj_t *video_button(lv_obj_t *parent, const char *text, int x, int y, int w, int h,
                       lv_event_cb_t callback, void *arg = nullptr) {
    lv_obj_t *button = lv_button_create(parent);
    lv_obj_set_pos(button, x, y);
    lv_obj_set_size(button, w, h);
    lv_obj_set_style_bg_color(button, lv_color_hex(0x152230), 0);
    lv_obj_set_style_bg_opa(button, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(button, 1, 0);
    lv_obj_set_style_border_color(button, lv_color_hex(0x2a3a4a), 0);
    lv_obj_set_style_radius(button, 8, 0);
    lv_obj_set_style_pad_all(button, 0, 0);
    lv_obj_t *label = lv_label_create(button);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, app_font(), 0);
    lv_obj_set_style_text_color(label, lv_color_hex(0xeaf1f8), 0);
    lv_obj_set_width(label, w - 12);
    lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(label);
    lv_obj_add_event_cb(button, [](lv_event_t *) { touch_controls(); }, LV_EVENT_PRESSED, nullptr);
    if(callback) lv_obj_add_event_cb(button, callback, LV_EVENT_CLICKED, arg);
    return button;
}

void set_button_text(lv_obj_t *button, const std::string &text) {
    if(button && lv_obj_get_child_count(button) > 0)
        lv_label_set_text(lv_obj_get_child(button, 0), text.c_str());
}

lv_obj_t *panel_piece(lv_obj_t *parent, int y, int height) {
    lv_obj_t *piece = lv_obj_create(parent);
    lv_obj_remove_style_all(piece);
    lv_obj_set_pos(piece, 0, y);
    lv_obj_set_size(piece, video_.screen_width(), height);
    lv_obj_set_style_bg_color(piece, lv_color_hex(0x080e14), 0);
    lv_obj_set_style_bg_opa(piece, LV_OPA_COVER, 0);
    lv_obj_remove_flag(piece, LV_OBJ_FLAG_SCROLLABLE);
    return piece;
}

lv_obj_t *panel_label(lv_obj_t *parent, const std::string &text, int x, int y, int width,
                      const lv_font_t *font, lv_color_t color, lv_label_long_mode_t mode) {
    lv_obj_t *label = lv_label_create(parent);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, color, 0);
    lv_label_set_text(label, text.c_str());
    lv_obj_set_pos(label, x, y);
    lv_obj_set_width(label, width);
    lv_label_set_long_mode(label, mode);
    return label;
}

void build_controls() {
    const int width = video_.screen_width(), height = video_.screen_height();

    top_ = panel_piece(root_, 0, kTopHeight);
    panel_label(top_, request_.title, 24, 14, width - 210, app_font(), lv_color_hex(0xeaf1f8),
                LV_LABEL_LONG_DOT);
    video_button(top_, "收起", width - 148, 6, 124, 44,
                 [](lv_event_t *) { show_controls(false); });

    bar_ = panel_piece(root_, height - kBarHeight, kBarHeight);

    progress_ = lv_slider_create(bar_);
    lv_obj_set_pos(progress_, 24, 24);
    lv_obj_set_size(progress_, width - 48, 14);
    lv_slider_set_range(progress_, 0, 1000);
    lv_obj_set_ext_click_area(progress_, 18);
    lv_obj_set_style_bg_color(progress_, lv_color_hex(0x344963), LV_PART_MAIN);
    lv_obj_set_style_bg_color(progress_, accent(), LV_PART_INDICATOR);
    lv_obj_add_event_cb(
        progress_,
        [](lv_event_t *e) {
            const lv_event_code_t code = lv_event_get_code(e);
            if(code == LV_EVENT_PRESSED || code == LV_EVENT_PRESSING || code == LV_EVENT_RELEASED)
                touch_controls();
            if(code == LV_EVENT_PRESSED) dragging_ = true;
            if(code == LV_EVENT_VALUE_CHANGED) update_controls();
            if(code == LV_EVENT_RELEASED) {
                dragging_ = false;
                if(duration_ > 0) seek_to(duration_ * lv_slider_get_value(progress_) / 1000);
            }
            if(code == LV_EVENT_PRESS_LOST) dragging_ = false;
        },
        LV_EVENT_ALL, nullptr);

    time_label_ = panel_label(bar_, "", 24, 50, 340, app_font(), lv_color_hex(0xeaf1f8),
                              LV_LABEL_LONG_CLIP);
    state_label_ = panel_label(bar_, "", 372, 50, width - 396, small_font(), lv_color_hex(0x9aa4b2),
                               LV_LABEL_LONG_DOT);

    const int row = 100, button_height = 60;
    video_button(bar_, "-10秒", 24, row, 110, button_height, [](lv_event_t *) { seek_by(-10); });
    play_button_ =
        video_button(bar_, "暂停", 146, row, 136, button_height, [](lv_event_t *) { toggle_pause(); });
    video_button(bar_, "+10秒", 294, row, 110, button_height, [](lv_event_t *) { seek_by(10); });
    video_button(bar_, "静音", 416, row, 110, button_height, [](lv_event_t *) { toggle_mute(); });
    video_button(bar_, "−", 538, row, 64, button_height, [](lv_event_t *) { volume_change(-5); });
    video_button(bar_, "+", 614, row, 64, button_height, [](lv_event_t *) { volume_change(5); });
    fit_button_ = video_button(bar_, "填满", 690, row, 128, button_height,
                               [](lv_event_t *) { toggle_fit(); });
    sub_button_ = video_button(bar_, "字幕", 830, row, 92, button_height,
                               [](lv_event_t *) { show_subtitles(); });
    video_button(bar_, "停止", 934, row, 66, button_height, [](lv_event_t *) { stop_now(); });
}

void build_root(lv_obj_t *parent) {
    root_ = lv_obj_create(parent ? parent : lv_screen_active());
    lv_obj_remove_style_all(root_);
    lv_obj_set_pos(root_, 0, 0);
    lv_obj_set_size(root_, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(root_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(root_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(root_, LV_OBJ_FLAG_SCROLLABLE);
}

// ---- 进度 / 控制条刷新 -------------------------------------------------------
void update_controls() {
    if(!root_ || !progress_) return;
    const int64_t shown = dragging_
                              ? (duration_ > 0 ? duration_ * lv_slider_get_value(progress_) / 1000 : 0)
                              : (seek_target_ >= 0 ? seek_target_ : position_);
    lv_label_set_text(
        time_label_,
        (clock_text(shown) + " / " + (duration_ > 0 ? clock_text(duration_) : "--:--")).c_str());
    if(!dragging_ && duration_ > 0)
        lv_slider_set_value(progress_, int(std::clamp<int64_t>(shown * 1000 / duration_, 0, 1000)),
                            LV_ANIM_OFF);
    if(duration_ > 0 && !seeking_) lv_obj_remove_state(progress_, LV_STATE_DISABLED);
    else lv_obj_add_state(progress_, LV_STATE_DISABLED);

    std::string state;
    if(seeking_) state = "跳转中…";
    else if(!status_text_.empty()) state = status_text_;
    else if(!have_time_ || player_.frames() == 0) state = "缓冲中…";
    else state = paused_ || pause_on_start_ ? "已暂停" : "播放中";
    state += "  ·  音量 " + std::to_string(player_.volume()) + "%";
    lv_label_set_text(state_label_, state.c_str());

    set_button_text(play_button_, paused_ || pause_on_start_ ? "播放" : "暂停");
    set_button_text(fit_button_, request_.width_fill ? "填满" : "完整");
    set_button_text(sub_button_, subtitle_track_ < 0    ? "字幕:关"
                                 : !subtitle_error_.empty() ? "字幕:错"
                                 : subtitle_loading_   ? "字幕:…"
                                                       : "字幕:开");
}

void show_controls(bool visible) {
    if(!root_) return;
    if(panel_ || failed_) visible = true;  // 面板/错误页开着时控制条不藏
    controls_visible_ = visible;
    touch_controls();
    for(lv_obj_t *piece : {top_, bar_}) {
        if(visible) lv_obj_remove_flag(piece, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(piece, LV_OBJ_FLAG_HIDDEN);
    }
    video_.set_caption_inset(visible ? kBarHeight : 0);
    lv_obj_invalidate(root_);
    lv_obj_invalidate(lv_screen_active());
}

// ---- 播放控制 --------------------------------------------------------------
void toggle_pause() {
    if(seeking_ || !have_time_) {
        pause_on_start_ = !pause_on_start_;
        paused_ = false;
    } else {
        paused_ = !paused_;
        player_.set_paused(paused_);
        if(!paused_) watchdog_.resume(now_ms());
    }
    show_controls(true);
    update_controls();
}

void volume_change(int delta) {
    volume_ = std::clamp(volume_ + delta, 0, 100);
    if(volume_ > 0) unmute_volume_ = volume_;
    player_.set_volume(volume_);
    show_controls(true);
    update_controls();
}

void toggle_mute() {
    if(volume_ > 0) {
        unmute_volume_ = volume_;
        volume_ = 0;
    } else {
        volume_ = unmute_volume_ > 0 ? unmute_volume_ : 50;
    }
    player_.set_volume(volume_);
    show_controls(true);
    update_controls();
}

void toggle_fit() {
    request_.width_fill = !request_.width_fill;
    video_.set_mode(request_.width_fill);
    show_controls(true);
    update_controls();
}

void seek_to(int64_t target) {
    if(duration_ <= 0 || seeking_ || failed_) return;
    seek_target_ = std::clamp<int64_t>(target, 0, std::max<int64_t>(0, duration_ - kSeekSlack));
    show_controls(true);
    update_controls();
}

void seek_by(int seconds) {
    seek_to((seek_target_ >= 0 ? seek_target_ : position_) + (int64_t)seconds * 10000000);
}

void stop_now() {
    finish_session();
    player_.stop();
    hide_caption();
    video_.clear();
    finished_ = true;
}

void hide_caption() {
    caption_window_.reset();
    caption_cue_ = nullptr;
    caption_text_.clear();
    rendered_size_ = 0;
    video_.set_caption(nullptr, 0, 0);
}

// ---- 字幕 ------------------------------------------------------------------
std::vector<SubtitleTrack> track_list() {
    if(local_) return {SubtitleTrack {0, "本地字幕(同目录同名)", "vtt"}};
    return request_.playback.subtitles;
}

subtitles::Image render_text(const std::string &text, int size) {
    const std::string path =
        g_fonts.current_path().empty() ? g_fonts.default_font_path() : g_fonts.current_path();
    if(!subtitle_font_ || subtitle_font_size_ != size) {
        subtitle_font_ = g_fonts.load_styled(path, size, FontStyle::Normal);
        subtitle_font_size_ = size;
    }
    if(!subtitle_font_) throw std::runtime_error("没有可用的字幕字体");

    const int width = video_.screen_width() - 32;
    lv_point_t measured {};
    lv_text_get_size(&measured, text.c_str(), subtitle_font_, 0, 4, width - 16, LV_TEXT_FLAG_NONE);
    if(measured.y <= 0) return {};

    subtitles::Image image;
    image.width = width;
    image.height = std::clamp<int>(measured.y + 16, 1, 300);
    image.pixels.assign(size_t(image.width) * size_t(image.height), 0);

    // 借一块画布把字画进这块 ARGB。LVGL 的 ARGB8888 是**非预乘**的(见
    // lv_draw_sw_blend_to_argb8888.c 的 lv_color_32_32_mix:RGB 与 alpha 分开算),
    // 所以画完就能直接当 lv_image 的源交给 VideoLayer。
    lv_obj_t *canvas = lv_canvas_create(root_);
    lv_obj_add_flag(canvas, LV_OBJ_FLAG_HIDDEN);
    lv_canvas_set_buffer(canvas, image.pixels.data(), image.width, image.height,
                         LV_COLOR_FORMAT_ARGB8888);
    lv_layer_t layer;
    lv_canvas_init_layer(canvas, &layer);
    lv_draw_label_dsc_t dsc;
    lv_draw_label_dsc_init(&dsc);
    dsc.font = subtitle_font_;
    dsc.text = text.c_str();
    dsc.text_local = 1;
    dsc.align = LV_TEXT_ALIGN_CENTER;
    dsc.line_space = 4;
    dsc.bidi_dir = LV_BASE_DIR_AUTO;
    // 先八向黑描边再压白字:画面可能很亮,没描边就糊在背景里。
    dsc.color = lv_color_hex(0x000000);
    for(int dy = -2; dy <= 2; dy += 2)
        for(int dx = -2; dx <= 2; dx += 2) {
            if(!dx && !dy) continue;
            lv_area_t area {8 + dx, 8 + dy, image.width - 9 + dx, image.height - 9 + dy};
            lv_draw_label(&layer, &dsc, &area);
        }
    dsc.color = lv_color_hex(0xffffff);
    lv_area_t area {8, 8, image.width - 9, image.height - 9};
    lv_draw_label(&layer, &dsc, &area);
    lv_canvas_finish_layer(canvas, &layer);
    lv_obj_delete(canvas);
    return image;
}

void apply_caption(const subtitles::Image &image) {
    if(image.pixels.empty() || image.width <= 0 || image.height <= 0)
        video_.set_caption(nullptr, 0, 0);
    else
        video_.set_caption(image.pixels.data(), image.width, image.height);
    video_.set_caption_inset(controls_visible_ ? kBarHeight : 0);
}

void render_caption(const std::shared_ptr<const subtitles::Window> &window) {
    const subtitles::Cue *cue = window ? subtitles::bitmap_at(*window, position_) : nullptr;
    const std::string text = window ? subtitles::text_at(*window, position_) : std::string();
    if(caption_window_ == window && caption_cue_ == cue && caption_text_ == text &&
       rendered_size_ == subtitle_size_)
        return;
    caption_window_ = window;
    caption_cue_ = cue;
    caption_text_ = text;
    rendered_size_ = subtitle_size_;
    render_error_.clear();
    try {
        if(cue) apply_caption(subtitles::bitmap(*cue, subtitle_size_));
        else if(!text.empty()) apply_caption(render_text(text, subtitle_size_));
        else apply_caption(subtitles::Image {});
    } catch(const std::exception &e) {
        render_error_ = e.what();
        apply_caption(subtitles::Image {});
    }
}

void poll_subtitles() {
    std::shared_ptr<const subtitles::Window> window;
    if(stream_) {
        stream_->position(position_);
        const SubtitleStream::State state = stream_->state();
        subtitle_loading_ = state.loading;
        subtitle_error_ = state.error.empty() ? render_error_ : state.error;
        if(have_time_ && !seeking_ && subtitle_track_ >= 0) window = state.window;
    } else {
        subtitle_loading_ = false;
        subtitle_error_ = render_error_;
        if(subtitle_track_ >= 0) window = local_;
    }
    render_caption(window);
}

void select_subtitle(int index) {
    subtitle_track_ = index;
    subtitle_error_.clear();
    render_error_.clear();
    subtitle_loading_ = index >= 0 && stream_ != nullptr;
    hide_caption();
    if(stream_) stream_->select(index);
    close_subtitles();
    show_controls(true);
    update_controls();
}

void close_subtitles() {
    if(panel_) {
        lv_obj_delete(panel_);
        panel_ = nullptr;
    }
    panel_buttons_.clear();
    panel_index_ = 0;
    if(root_) lv_obj_invalidate(root_);
}

void show_subtitles() {
    if(!root_) return;
    if(panel_) {
        close_subtitles();
        return;
    }
    const int width = video_.screen_width(), height = video_.screen_height();
    const std::vector<SubtitleTrack> tracks = track_list();

    panel_ = lv_obj_create(root_);
    lv_obj_remove_style_all(panel_);
    lv_obj_set_pos(panel_, 0, 0);
    lv_obj_set_size(panel_, width, height);
    lv_obj_set_style_bg_color(panel_, lv_color_hex(0x080e14), 0);
    lv_obj_set_style_bg_opa(panel_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(panel_, LV_OBJ_FLAG_SCROLLABLE);

    panel_label(panel_, "字幕", 32, 24, width - 300, app_font(), lv_color_hex(0xeaf1f8),
                LV_LABEL_LONG_CLIP);
    panel_label(panel_,
                subtitle_error_.empty()
                    ? "Emby 的字幕按窗口取;本地文件读同目录同名的 .srt/.vtt"
                    : subtitle_error_,
                32, 76, width - 320, small_font(), lv_color_hex(0x9aa4b2), LV_LABEL_LONG_DOT);

    auto size_change = [](lv_event_t *e) {
        const int delta = (int)(intptr_t)lv_event_get_user_data(e);
        subtitle_size_ = std::clamp(subtitle_size_ + delta, kSubtitleMin, kSubtitleMax);
        rendered_size_ = 0;
        close_subtitles();
        show_subtitles();
    };
    video_button(panel_, "A−", width - 200, 44, 84, 56, size_change, (void *)(intptr_t)-4);
    video_button(panel_, "A+", width - 104, 44, 84, 56, size_change, (void *)(intptr_t)4);

    lv_obj_t *list = lv_obj_create(panel_);
    lv_obj_remove_style_all(list);
    lv_obj_set_pos(list, 24, 132);
    lv_obj_set_size(list, width - 48, height - 200);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(list, LV_OBJ_FLAG_SCROLLABLE);
    panel_buttons_.clear();
    panel_index_ = 0;

    auto add = [&](const std::string &text, int index) {
        const size_t slot = panel_buttons_.size();
        lv_obj_t *button = video_button(list, text.c_str(), 4, int(slot) * 64, width - 64, 56,
                                        [](lv_event_t *e) {
                                            select_subtitle(
                                                (int)(intptr_t)lv_event_get_user_data(e));
                                        },
                                        (void *)(intptr_t)index);
        if(index == subtitle_track_) {
            panel_index_ = slot;
            lv_obj_set_style_border_width(button, 2, 0);
            lv_obj_set_style_border_color(button, accent(), 0);
        }
        panel_buttons_.push_back(button);
    };
    add("关闭", -1);
    for(const SubtitleTrack &track : tracks)
        add(std::to_string(track.index) + "  ·  " + track.title, track.index);

    panel_label(panel_,
                tracks.empty() ? "这一路源里没有字幕轨" : "上下选 · 回车应用 · ✕ 返回", 32,
                height - 56, width - 64, small_font(), lv_color_hex(0x9aa4b2),
                LV_LABEL_LONG_DOT);
    show_controls(true);
    lv_obj_invalidate(root_);
}

// ---- 起播 / 跳转 / 收尾 -----------------------------------------------------
void build_error_panel() {
    if(error_panel_) return;
    const int width = video_.screen_width();
    error_panel_ = lv_obj_create(root_);
    lv_obj_remove_style_all(error_panel_);
    lv_obj_set_size(error_panel_, width - 200, 220);
    lv_obj_center(error_panel_);
    lv_obj_set_style_bg_color(error_panel_, lv_color_hex(0x1b1013), 0);
    lv_obj_set_style_bg_opa(error_panel_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(error_panel_, 2, 0);
    lv_obj_set_style_border_color(error_panel_, lv_color_hex(0x6b2330), 0);
    lv_obj_set_style_radius(error_panel_, 12, 0);
    lv_obj_remove_flag(error_panel_, LV_OBJ_FLAG_SCROLLABLE);
    panel_label(error_panel_, "播放失败", 24, 20, width - 260, app_font(), lv_color_hex(0xffb4b4),
                LV_LABEL_LONG_CLIP);
    panel_label(error_panel_, error_text_, 24, 66, width - 260, small_font(),
                lv_color_hex(0xe0cdd0), LV_LABEL_LONG_WRAP);
    panel_label(error_panel_, "按任意键返回", 24, 168, width - 260, small_font(),
                lv_color_hex(0x9aa4b2), LV_LABEL_LONG_CLIP);
    lv_obj_move_foreground(error_panel_);
}

void fail(const std::string &message) {
    if(failed_) return;
    failed_ = true;
    error_text_ = message;
    finished_ = false;
    player_.stop();
    hide_caption();
    video_.clear();
    build_error_panel();
    std::fprintf(stderr, "[video] 播放失败:%s\n", message.c_str());
}

void start_stream() {
    PlaybackSource source;
    if(request_.client) {
        source.url = request_.playback.url;
        source.start = request_.playback.start;
        source.duration = request_.playback.duration;
    } else {
        source = request_.source;
    }
    const std::string error = player_.start(source);
    started_ = true;
    duration_ = player_.duration();
    if(!error.empty()) {
        fail(error);
        return;
    }
    player_.set_volume(volume_);
    position_ = source.start;
    have_time_ = false;
    reported_ = false;
    session_done_ = false;
    paused_ = pause_on_start_ = false;
    status_text_.clear();
    seek_target_ = -1;
    start_ms_ = last_report_ = now_ms();
    controls_touched_ = start_ms_;
    watchdog_.reset(start_ms_);
    video_.clear();
    hide_caption();
    update_controls();
}

void begin_seek() {
    const int64_t target = seek_target_;
    seek_target_ = -1;
    show_controls(true);
    hide_caption();
    seeking_ = true;

    if(!request_.client) {
        // 本地文件:带新的 -ss 重启 ffmpeg 就行,不碰网络。
        const bool resume_paused = paused_ || pause_on_start_;
        const std::string error = player_.seek(target);
        seeking_ = false;
        if(!error.empty()) {
            fail(error);
            return;
        }
        duration_ = player_.duration();
        position_ = target;
        have_time_ = false;
        pause_on_start_ = resume_paused;
        paused_ = false;
        start_ms_ = now_ms();
        watchdog_.reset(start_ms_);
        video_.clear();
        update_controls();
        return;
    }

    if(busy_) {
        seeking_ = false;
        return;
    }
    pause_on_start_ = paused_ || pause_on_start_;
    MediaClient *client = request_.client;
    const Playback old = request_.playback;
    const int64_t ticks = position_;
    const bool moved = reported_ || have_time_;
    StreamOptions options = request_.playback.options;
    options.subtitle = -1;
    auto next = std::make_shared<Playback>();
    seek_next_ = next;
    player_.stop();
    have_time_ = false;
    update_controls();

    // 旧的转码会话得先掐掉;新的取回来才能起播。整个过程在后台,主循环照常画画面。
    if(!work(
           [client, old, ticks, moved, target, options, next]() {
               if(moved) client->report(old, "Stopped", ticks);
               client->stop_transcode(old);
               *next = client->playback(old.item, target, options);
           },
           []() {
               seeking_ = false;
               if(seek_next_) {
                   request_.playback = *seek_next_;
                   request_.playback.options.subtitle = subtitle_track_;
                   seek_next_.reset();
               }
               start_stream();
           },
           true))
        seeking_ = false;
}

}  // namespace

// ============================================================================
namespace ui_player {

bool active() { return opened_ && root_ != nullptr; }

bool finished() { return finished_; }

void open(lv_obj_t *parent, Request request) {
    close();
    request_ = std::move(request);

    opened_ = true;
    finished_ = failed_ = started_ = false;
    error_text_.clear();
    status_text_.clear();
    controls_visible_ = true;
    dragging_ = false;
    position_ = duration_ = 0;
    have_time_ = reported_ = false;
    paused_ = pause_on_start_ = false;
    seek_target_ = -1;
    subtitle_track_ = -1;
    subtitle_size_ = 32;
    rendered_size_ = 0;
    subtitle_error_.clear();
    render_error_.clear();
    subtitle_loading_ = false;
    session_done_ = false;
    seeking_ = false;
    seek_next_.reset();
    volume_ = player_.volume();

    build_root(parent);
    video_.attach(root_);
    video_.set_mode(request_.width_fill);
    build_controls();

    if(request_.client) {
        stream_ = std::make_unique<SubtitleStream>(*request_.client, request_.playback);
    } else if(!request_.subtitle_text.empty()) {
        // 坏掉的字幕文件不该把 app 带走:subtitles::vtt() 在校验不过时是抛异常的,
        // 而这里的正文来自共享目录 / 用户自己放的同名字幕,不是可信输入。
        try {
            local_ = std::make_shared<const subtitles::Window>(subtitles::vtt(
                request_.subtitle_text, 0, std::numeric_limits<int64_t>::max()));
            subtitle_track_ = 0;
        } catch(...) {
            subtitle_error_ = "本地字幕解析失败,已忽略。";
        }
    }

    start_stream();
    show_controls(true);
    if(!failed_) update_controls();
}

void close() {
    if(!opened_) return;
    finish_session();
    player_.stop();
    if(stream_) stream_->select(-1);
    stream_.reset();
    local_.reset();
    hide_caption();
    video_.detach();
    error_panel_ = nullptr;  // 随 root_ 一起删
    if(root_) lv_obj_delete(root_);
    root_ = top_ = bar_ = panel_ = progress_ = time_label_ = state_label_ = nullptr;
    play_button_ = fit_button_ = sub_button_ = nullptr;
    panel_buttons_.clear();
    panel_index_ = 0;
    caption_window_.reset();
    caption_cue_ = nullptr;
    caption_text_.clear();
    request_ = Request {};
    opened_ = finished_ = failed_ = started_ = false;
    busy_ = false;
    job_seek_ = false;
    completed_ = nullptr;
    seeking_ = false;
    seek_next_.reset();
    reap_jobs();
    lv_obj_invalidate(lv_screen_active());
}

void tick() {
    if(!root_) return;

    // 后台任务(跳转取流 / 进度上报)收尾。
    if(busy_ && job_.valid() &&
       job_.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready) {
        const std::string error = job_.get();
        const bool was_seek = job_seek_;
        busy_ = false;
        job_seek_ = false;
        std::function<void()> done = std::move(completed_);
        completed_ = nullptr;
        if(!error.empty()) {
            if(was_seek) {
                seeking_ = false;
                fail(error);
            } else {
                std::fprintf(stderr, "[video] 进度上报失败:%s\n", error.c_str());
            }
        } else if(done) {
            done();
        }
    }
    reap_jobs();
    if(failed_) return;

    if(player_.tick()) {
        const uint32_t *pixels = nullptr;
        int width = 0, height = 0, aspect_n = 1, aspect_d = 1;
        if(player_.frame(&pixels, &width, &height, &aspect_n, &aspect_d)) {
            video_.set_frame(pixels, width, height, aspect_n, aspect_d);
            watchdog_.frame(now_ms());
        }
    }
    if(player_.playing()) {
        position_ = player_.position();
        have_time_ = player_.have_position();
    }
    const uint32_t now = now_ms();
    duration_ = player_.duration();

    if(player_.ended() && !busy_ && !seeking_) {
        const std::string error = player_.error();
        if(!error.empty()) {
            fail(error);
            return;
        }
        if(duration_ > 0) {
            position_ = duration_;
            have_time_ = true;
        }
        update_controls();
        finish_session();
        finished_ = true;
        return;
    }

    if(!seeking_ && player_.playing() &&
       (watchdog_.stalled(now, paused_ || pause_on_start_) ||
        (!have_time_ && now - start_ms_ > kStartTimeoutMs))) {
        fail("画面卡住了,已停止播放");
        return;
    }

    // 跳转期间攒下的「暂停」等新一路真出了画再补:ffmpeg 到时才停得住。
    if(pause_on_start_ && !seeking_ && have_time_ && player_.frames() > 0 && player_.playing()) {
        paused_ = true;
        pause_on_start_ = false;
        player_.set_paused(true);
        watchdog_.resume(now);
    }

    poll_subtitles();
    if(now - last_controls_ > 250) {
        update_controls();
        last_controls_ = now;
    }
    if(controls_visible_ && !panel_ && !paused_ && !pause_on_start_ && !seeking_ && have_time_ &&
       !dragging_ && now - controls_touched_ > kAutoHideMs)
        show_controls(false);
    if(seek_target_ >= 0 && !busy_) begin_seek();

    if(request_.client && have_time_ && !busy_ && !seeking_ && !paused_ &&
       now - last_report_ >= kReportMs) {
        last_report_ = now;
        MediaClient *client = request_.client;
        Playback playback = request_.playback;
        playback.options.subtitle = subtitle_track_;
        const int64_t ticks = position_;
        const bool is_paused = paused_;
        const std::string event = reported_ ? "Progress" : "";
        work(
            [client, playback, ticks, is_paused, event]() {
                client->report(playback, event, ticks, is_paused);
            },
            []() { reported_ = true; }, false);
    }
}

bool handle_key(int key) {
    if(!root_) return false;
    if(key == KEY_POWER) return true;  // app 里不做电源菜单
    if(key == KEY_BACK_TO_LAUNCHER) return false;  // 交给上层:回启动器
    if(key == KEY_VOLUME_UP || key == KEY_VOLUME_DOWN || key == KEY_BACKLIGHT_UP ||
       key == KEY_BACKLIGHT_DOWN)
        return false;  // 全局音量/背光,别吃
    if(key >= 'A' && key <= 'Z') key += 'a' - 'A';

    if(failed_) {  // 错误页:任意键收起,回浏览页
        finished_ = true;
        return true;
    }

    if(panel_) {
        if(key == 27 || key == 's') {
            close_subtitles();
            show_controls(true);
            return true;
        }
        const size_t count = panel_buttons_.size();
        if(count && (key == KEY_DOWN || key == 'j' || key == 'd' || key == ' '))
            panel_index_ = (panel_index_ + 1) % count;
        else if(count && (key == KEY_UP || key == 'k' || key == 'a'))
            panel_index_ = (panel_index_ + count - 1) % count;
        else if(key == 10 || key == 13) {
            if(panel_index_ == 0) {
                select_subtitle(-1);
            } else {
                const std::vector<SubtitleTrack> tracks = track_list();
                const size_t pick = panel_index_ - 1;
                select_subtitle(pick < tracks.size() ? tracks[pick].index : -1);
            }
            return true;
        } else {
            return true;  // 面板开着时别的键都别落到播放控制上
        }
        for(size_t i = 0; i < panel_buttons_.size(); ++i) {
            lv_obj_set_style_border_width(panel_buttons_[i], i == panel_index_ ? 2 : 0, 0);
            lv_obj_set_style_border_color(panel_buttons_[i], accent(), 0);
        }
        lv_obj_scroll_to_view(panel_buttons_[panel_index_], LV_ANIM_OFF);
        return true;
    }

    if(key == 27) {  // ✕ 短按 = 停播回浏览
        finished_ = true;
        return true;
    }
    if(key == 10 || key == 13 || key == ' ') {
        toggle_pause();
        return true;
    }
    if(key == KEY_LEFT || key == 'a') {
        seek_by(-10);
        return true;
    }
    if(key == KEY_RIGHT || key == 'd') {
        seek_by(10);
        return true;
    }
    if(key == KEY_PAGE_UP || key == 'q') {
        seek_by(-60);
        return true;
    }
    if(key == KEY_PAGE_DOWN || key == 'e') {
        seek_by(60);
        return true;
    }
    if(key == KEY_UP) {
        volume_change(5);
        return true;
    }
    if(key == KEY_DOWN) {
        volume_change(-5);
        return true;
    }
    if(key == 'h') {
        show_controls(!controls_visible_);
        return true;
    }
    if(key == 'f') {
        toggle_fit();
        return true;
    }
    if(key == 'm' || key == 'v') {
        toggle_mute();
        return true;
    }
    if(key == 's') {
        show_subtitles();
        return true;
    }
    return true;  // 播放视图是独占的:没认出来的键也吃掉,别让它们去动底下的浏览页
}

void tap(int x, int y, lv_obj_t *obj) {
    (void)x;
    (void)y;
    if(!root_) return;
    if(failed_) {
        finished_ = true;
        return;
    }
    // 点在控制条/面板上:那是各控件自己的回调在管,这里只更新「别自动藏」的计时。
    for(lv_obj_t *ancestor : {top_, bar_, panel_}) {
        for(lv_obj_t *node = obj; node && ancestor; node = lv_obj_get_parent(node))
            if(node == ancestor) {
                touch_controls();
                return;
            }
    }
    show_controls(!controls_visible_);
}

}  // namespace ui_player
