#pragma once

#include <string>
#include <vector>

#include "api.h"
#include "video.h"

// 界面状态。所有状态都只在主线程动:后台线程只跑网络 I/O 并把结果扔回 future,
// app_tick() 在主线程里 apply。所以这些结构不需要锁,ui.cpp 也直接读 app_view()。
//
// 播放中 g_page 仍停在 Detail —— 上游就是这么写的,界面靠 playing 这个标志决定
// 画视频页还是详情页,返回时不用再去记「从哪来」。

enum class Page { Home, Search, Saved, History, Account, Detail };
enum class Load { Idle, Loading, Done, Failed };

struct Card {
    std::string bvid, title, author, poster;
    // 封面在 CDN 上的地址。poster 是下载到本机之后的路径;两者都要留着 ——
    // 只有 pic 才能重新下一张封面(缓存被挤掉之后),只有 poster 才是能直接显示的。
    std::string pic;
    int duration = 0;
};

struct Part {
    long long cid = 0;
    std::string name;
    int duration = 0;
};

struct Detail {
    std::string bvid, title, author, desc, poster;
    std::string pic;      // 封面 CDN 地址,同上
    std::vector<Part> parts;
    bool valid = false;
};

// 每页几张卡:1024×768 比上游的 800×340 宽裕,排 3 列 × 2 行。
extern const int kPerPage;
extern const int kCols;
extern const int kRows;

struct AppView {
    Page page = Page::Home;
    Load load = Load::Idle;
    bool busy = false;
    std::string status;             // 底部状态行 / 播放页的提示
    std::vector<Card> cards;
    int offset = 0;                 // 当前页第一张的下标
    int selected = 0;               // 页内选中项
    int api_page = 1;               // 接口页码
    bool more = false;              // 还有下一页
    std::string query;
    Detail detail;
    bool saved = false;             // 详情页那个视频在不在本机收藏里
    int part = 0;                   // 选中的分 P
    std::string account_name = "游客";
    bool logged_in = false;
    std::string qr_url;             // 非空 = 有二维码可显示

    // 播放
    bool playing = false;
    bool paused = false, loaded = false;
    double position = 0;
    int duration = 0;
    int source_w = 0, source_h = 0;
    std::string video_error;
    bool fill = true;               // 画面填满宽度 / 保持完整比例
    bool controls = true;           // 播放控制条是否可见
    int volume = -1;                // 0..100;硬件读不到时 -1
    bool muted = false;
};

void app_start();
// 主循环每圈调一次:收后台任务结果、poll 播放器、推进定时的事(二维码轮询、控件自动隐藏)。
void app_tick();
AppView app_view();
unsigned long long app_revision();   // 状态变过就自增
unsigned long long app_epoch();      // 页面结构变过就自增(界面据此整片重建)

// 返回 true = 这个键被吃掉了。
bool app_key(int key);

// 播放画面。只在主线程读(ui.cpp 每帧拿它刷 canvas)。
const bili::VideoPlayer &app_player();
void app_set_viewport(int w, int h);

// 界面按钮/点击直接调这些。
void app_navigate(Page p);
void app_open_detail(int index, bool autoplay);
void app_adjacent(int delta);        // 详情页/播放中切上一个(-1)下一个(+1)
void app_part_step(int delta);
void app_start_video();
void app_stop_video();
void app_toggle_pause();
void app_seek(double seconds);
void app_seek_relative(double delta);
void app_toggle_saved();
void app_toggle_fill();
void app_toggle_controls();
void app_toggle_mute();
void app_make_qr();
void app_logout();
void app_reload();
void app_select(int index);
void app_move_selection(int delta);
void app_page_step(int dir);
void app_delete_current();
bool app_search_submit(const std::string &query);
void app_set_status(const std::string &text);
