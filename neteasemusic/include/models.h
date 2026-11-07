#pragma once

#include <cstdint>
#include <string>
#include <vector>

// 和 Go 版的 viewMode 一一对应,顺序也别改 —— 有几处回退逻辑按顺序比的。
enum class ViewMode : uint8_t {
    Home = 0,
    Menu,
    Login,
    Search,
    HotSearch,
    UserPlaylists,
    PlaylistSongs,
    DailySongs,
    RecommendPlaylists,
    Comments,
    Lyrics,
    Playlist,
    LocalMusic,
    Settings,
    DownloadQueue,
    Help,
    // Go 版有这一屏,这边照启动器的约定改成直接退出了 —— 值留着,不然下面那些
    // 会跟着挪位。
    ExitConfirm,
    CommentDetail,
    // 全屏封面是这边新加的,Go 版里没有,所以只能挂在最后 —— 上面那些值的
    // 编号一个都不能动。
    Cover,
    // 推荐那三屏也是这边加的,同样只能往后排。
    SimiSong,
    Heartbeat,
    PersonalFm,
    // 新视图只能追加，前面的编号要和旧版保持兼容。
    PlaylistSearch,
};

struct Song {
    int64_t id = 0;
    std::string name;
    std::string artists;
    std::string album;
    int duration_ms = 0;
    std::string url;
    std::string path;      // 本地播放时用的文件名
    std::string cover_url;
    bool local = false;
};

struct LyricLine {
    int time_ms = 0;
    std::string text;
};

struct UserProfile {
    int64_t id = 0;
    std::string nickname;
};

struct Playlist {
    int64_t id = 0;
    std::string name;
    int track_count = 0;
    // 网易云给系统歌单打的那个标记(5 = 我喜欢的音乐)。心动模式要拿它的 id 当
    // 种子歌单,所以只能靠这个字段从用户歌单里把它认出来。
    int special_type = 0;
};

struct SongComment {
    std::string user;
    std::string content;
    int liked_count = 0;
    int64_t time_ms = 0;
};

struct AudioQuality {
    const char *label;
    int br;
};

struct EQPreset {
    const char *label;
    const char *filter;
};

enum class DownloadState : uint8_t { Pending, Active, Done, Failed };

struct DownloadTask {
    int64_t id = 0;
    Song song;
    DownloadState state = DownloadState::Pending;
    std::string path;
    std::string error;
};
