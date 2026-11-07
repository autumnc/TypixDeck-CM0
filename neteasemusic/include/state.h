#pragma once

#include "models.h"
#include "store.h"

#include <cstdint>
#include <string>
#include <vector>

// 一份 UI 需要的全部状态。渲染层只读它,所有写都在 app.cpp 里发生。
struct AppState {
    ViewMode mode = ViewMode::Home;

    std::string query;
    std::vector<Song> results;
    std::vector<std::string> hot_keywords;
    std::vector<Song> queue;
    Song current_song;
    std::vector<Playlist> playlists;
    std::vector<Playlist> recommend_playlists;
    std::vector<Playlist> playlist_search_results;
    // 搜歌单视图的焦点：false = 搜索框（输入/Enter 发起搜索），true = 结果列表。
    bool playlist_search_list_focus = false;
    std::vector<Song> playlist_songs;
    std::vector<Song> daily_songs;
    std::vector<Song> similar_songs;
    std::vector<Song> heartbeat_songs;
    // 这两屏的标题里带着种子歌名,所以由 app.cpp 拼好放这儿,ui 直接画。
    std::string similar_title;
    std::string heartbeat_title;
    std::vector<SongComment> comments;
    std::string active_comment_title;
    ViewMode comment_back_mode = ViewMode::Comments;
    int comment_scroll = 0;
    ViewMode playlist_back_mode = ViewMode::Menu;
    std::vector<Song> local_songs;
    std::vector<DownloadTask> downloads;
    std::string active_playlist_name;
    UserProfile profile;
    bool logged_in = false;
    bool online = false;

    // 「我喜欢的音乐」那张歌 ID 表。首页那颗心亮不亮全看它 —— 登录后拉一次,之后
    // 按 l 就在本地增删,不再问接口。liked_known 表示这张表是不是真的取回来了
    // (没登录、离线、接口失败都是 false),心这时保持暗的。
    std::vector<int64_t> liked_ids;
    bool liked_known = false;

    // 私人FM 是它自己的一条流,不占 g_state.queue —— 进 FM 不会把用户攒的播放
    // 列表冲掉,想留哪首按 s 单独加过去。一批只有三五首,放到快见底了再拉一批
    // 接上。fm_active 为真时一首放完自动续下一首。
    std::vector<Song> fm_songs;
    int fm_index = -1;
    bool fm_active = false;
    bool fm_loading = false;

    int menu_selected = 0;
    int settings_selected = 0;
    int login_field = 0;  // 0 = 手机号, 1 = 验证码
    std::string login_phone;
    std::string login_captcha;
    uint32_t sms_until_ms = 0;  // 验证码倒计时到点时间,0 = 不在倒计时

    int selected = 0;
    int current = -1;
    uint64_t active_gen = 0;

    // 首页默认就带歌名/歌手/进度这三行信息,唱盘占上面那块地方;按 i 或上划
    // 可以把这三行收起来,让唱盘铺满标题栏和状态栏之间的整块地方。
    bool info_open = true;

    bool playing = false;
    bool paused = false;
    // 解码追不上下载,正在等网络。和 notice 不是一回事:notice 是「有事发生」,
    // 这个只是当前状态,底部提示条空着的时候才顶上「缓冲中...」。
    bool buffering = false;
    int position_ms = 0;
    int duration_ms = 0;

    int volume = 60;
    uint32_t volume_until_ms = 0;

    int battery = 0;
    bool has_battery = false;

    int quality_index = 2;
    int eq_index = 0;
    int font_size = kDefaultFontSize;

    std::string notice;
    // 提示条自己收回去:到点时间(0 = 不收)+ 那一句的原话。到点时只有提示条还
    // 显示着这句话才清 —— 期间要是被别的消息顶掉了(比如喜欢失败),那已经不是
    // 我们的话了,替它收掉的话那条错误就一闪而没。
    uint32_t notice_until_ms = 0;
    std::string notice_until_text;
    bool loading = false;

    std::vector<LyricLine> lyrics;
    // 歌词视图当前顶到哪一行。播放时跟着高亮行走;用户自己上下翻就停在他翻到的
    // 位置,直到高亮行真的变了才重新跟上。
    int lyric_offset = 0;
};
