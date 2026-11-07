#pragma once

#include "models.h"

#include <cstdint>
#include <string>
#include <vector>

class JsonValue;

// 网易云 weapi 客户端。和 Go 版的 cloudAPI 一一对应:同样的端点、同样的重试策略、
// 同样的 cookie 合并规则。
//
// 每个方法都是「阻塞 + 返回 bool」:失败时把原因写进 err(中文,直接能给用户看)。
// 调用方一律在工作线程上跑,结果再 post 回主线程。
//
// cookie 归对象自己管:每次响应的 Set-Cookie 都会并进来(decodeResponse 那一步),
// 登录成功后的 cookie 也自动落进去,后面带 csrf_token 的请求才拿得到 __csrf。
class CloudApi {
public:
    explicit CloudApi(std::string base = "https://music.163.com");

    void set_cookie(const std::string &cookie);
    const std::string &cookie() const { return cookie_; }

    bool account(UserProfile &out, std::string &err);
    bool send_login_captcha(const std::string &phone, std::string &err);
    bool login_cellphone(const std::string &phone, const std::string &captcha, UserProfile &out,
                         std::string &err);

    bool user_playlists(int64_t uid, int limit, std::vector<Playlist> &out, std::string &err);
    bool playlist_songs(int64_t id, std::vector<Song> &out, std::string &err);
    bool recommend_playlists(int limit, std::vector<Playlist> &out, std::string &err);
    bool daily_songs(int limit, std::vector<Song> &out, std::string &err);

    bool search(const std::string &keywords, int limit, std::vector<Song> &out, std::string &err);
    bool search_playlists(const std::string &keywords, int limit, std::vector<Playlist> &out,
                          std::string &err);
    bool hot_search(std::vector<std::string> &out, std::string &err);

    bool song_comments(int64_t id, int limit, std::vector<SongComment> &out, std::string &err);
    bool playlist_comments(int64_t id, int limit, std::vector<SongComment> &out, std::string &err);

    bool song_url(int64_t id, int br, std::string &url, int &duration_ms, std::string &err);
    bool lyrics(int64_t id, std::vector<LyricLine> &out, std::string &err);

    // 喜欢 = 把歌加进「我喜欢的音乐」那个歌单。like_song 是增删,liked_songs 拉
    // 回整张 ID 表。两个都要登录(请求里带 csrf_token)。
    bool like_song(int64_t id, bool like, std::string &err);
    bool liked_songs(int64_t uid, std::vector<int64_t> &out, std::string &err);

    // 推荐三件套,也要登录。
    // personal_fm 是私人FM:一次只给三五首,「接着往下推」由服务端记在 cookie 的
    // 会话上,所以想续批就再调一次,不用额外传参。
    // similar_songs 给一首歌找相似的。
    // heartbeat_songs 是心动模式:以 liked_playlist_id(我喜欢的音乐那个歌单)为底,
    // 围绕 seed_song_id 这首红心歌推一批出来。
    bool personal_fm(std::vector<Song> &out, std::string &err);
    bool similar_songs(int64_t song_id, std::vector<Song> &out, std::string &err);
    bool heartbeat_songs(int64_t seed_song_id, int64_t liked_playlist_id,
                         std::vector<Song> &out, std::string &err);

private:
    // 加密 + POST + 重试 + 合并 cookie。成功时 payload 是解出来的 JSON 对象。
    // cookie_override 非空时替换本次请求的 Cookie 头(响应里的 Set-Cookie 照样并回
    // cookie_):风控敏感的写接口要在 cookie 上补客户端标识,见 like_song。
    bool post_weapi(const std::string &path, const JsonValue &data, JsonValue &payload,
                    std::string &err, const std::string &cookie_override = "");
    bool resource_comments(const std::string &action, const std::string &resource_id, int limit,
                           std::vector<SongComment> &out, std::string &err);
    std::string csrf_token() const;

    std::string base_;
    std::string cookie_;
};

// 歌词文本 → 时间轴。[mm:ss.xxx] 前缀可以一行多个,正文为空的行丢掉。
std::vector<LyricLine> parse_lyrics(const std::string &text);

// 当前播放进度落在第几行歌词上。空表返回 -1。
int active_lyric_index(const std::vector<LyricLine> &lines, int position_ms);
