#include "api.h"

#include "crypto.h"
#include "http.h"
#include "json_parser.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace {

constexpr int kMaxAttempts = 3;

// JsonValue 把数字一律存成 double,id 这种 64 位整数得自己转 —— asInt() 是 32 位的,
// 网易云的歌曲 id 早就越过 2^31 了。
int64_t json_int64(const JsonValue &value, int64_t fallback = 0) {
    if(!value.isNumber()) return fallback;
    return (int64_t)value.asNumber();
}

bool retryable_status(int status) {
    return status == 502 || status == 503 || status == 504;
}

std::string compact_body(const std::string &body) {
    // 只用来拼错误信息:压掉换行/连续空白,再按字符(不是字节)截 80 个。
    std::string out;
    bool last_space = false;
    for(char c : body) {
        const bool space = (c == '\n' || c == '\r' || c == '\t' || c == ' ');
        if(space) {
            if(!last_space && !out.empty()) out.push_back(' ');
            last_space = true;
        } else {
            out.push_back(c);
            last_space = false;
        }
    }
    while(!out.empty() && out.back() == ' ') out.pop_back();

    size_t offset = 0;
    size_t chars = 0;
    while(offset < out.size() && chars < 80) {
        const unsigned char c = (unsigned char)out[offset];
        size_t len = 1;
        if((c & 0xE0) == 0xC0) len = 2;
        else if((c & 0xF0) == 0xE0) len = 3;
        else if((c & 0xF8) == 0xF0) len = 4;
        if(offset + len > out.size()) break;
        offset += len;
        chars++;
    }
    if(offset >= out.size()) return out;
    return out.substr(0, offset) + "...";
}

bool check_api_code(const std::string &action, int code, const std::string &message,
                    std::string &err) {
    if(code == 0 || code == 200) return true;
    char buf[32];
    snprintf(buf, sizeof(buf), "%s失败 %d", action.c_str(), code);
    err = message.empty() ? std::string(buf) : std::string(buf) + ": " + message;
    return false;
}

// 响应 cookie 合并进已有 cookie。同名以响应里的为准(登录就是这样拿到 MUSIC_U 的)。
std::string merge_cookies(const std::string &existing, const std::string &incoming) {
    std::vector<std::pair<std::string, std::string>> pairs;
    auto ingest = [&pairs](const std::string &text) {
        size_t pos = 0;
        while(pos <= text.size()) {
            const size_t semi = text.find(';', pos);
            const std::string item =
                text.substr(pos, semi == std::string::npos ? std::string::npos : semi - pos);
            const size_t eq = item.find('=');
            if(eq != std::string::npos && eq > 0) {
                std::string name = item.substr(0, eq);
                const std::string value = item.substr(eq + 1);
                while(!name.empty() && (name.front() == ' ' || name.front() == '\t')) name.erase(0, 1);
                while(!name.empty() && (name.back() == ' ' || name.back() == '\t')) name.pop_back();
                if(!name.empty() && !value.empty()) {
                    auto it = std::find_if(pairs.begin(), pairs.end(),
                                           [&name](const std::pair<std::string, std::string> &p) {
                                               return p.first == name;
                                           });
                    if(it != pairs.end())
                        it->second = value;
                    else
                        pairs.emplace_back(name, value);
                }
            }
            if(semi == std::string::npos) break;
            pos = semi + 1;
        }
    };
    ingest(existing);
    ingest(incoming);

    if(pairs.empty()) return std::string();
    // Go 版按名字排序,是为了让 cookie 串稳定(同样的输入给同样的输出)。照做。
    std::sort(pairs.begin(), pairs.end(),
              [](const std::pair<std::string, std::string> &a,
                 const std::pair<std::string, std::string> &b) { return a.first < b.first; });
    std::string out;
    for(const auto &pair : pairs) {
        if(!out.empty()) out += "; ";
        out += pair.first + "=" + pair.second;
    }
    return out;
}

// 风控敏感的写接口(喜欢这类)会看请求像不像 PC 网页端。cookie 里只有 MUSIC_U 和
// __csrf 时会被判成异常,直接回 -460 Cheating —— 只读接口不看这两项,所以缺了
// 一直没暴露。补 os/appver;同名项先剔掉,别在请求头里留下两个 os。
std::string with_pc_client_cookie(const std::string &cookie) {
    std::string out;
    size_t pos = 0;
    while(pos <= cookie.size()) {
        const size_t semi = cookie.find(';', pos);
        std::string item =
            cookie.substr(pos, semi == std::string::npos ? std::string::npos : semi - pos);
        const size_t begin = item.find_first_not_of(" \t");
        if(begin != std::string::npos) item.erase(0, begin);
        const size_t end = item.find_last_not_of(" \t");
        if(end != std::string::npos) item.erase(end + 1);
        if(!item.empty() && item.compare(0, 3, "os=") != 0 && item.compare(0, 7, "appver=") != 0) {
            if(!out.empty()) out += "; ";
            out += item;
        }
        if(semi == std::string::npos) break;
        pos = semi + 1;
    }
    if(!out.empty()) out += "; ";
    out += "os=pc; appver=2.9.7";
    return out;
}

// apiTrack 的兼容字段:老接口给 artists/album/duration,新接口给 ar/al/dt。
std::vector<Song> songs_from_tracks(const JsonValue &tracks) {
    std::vector<Song> songs;
    if(!tracks.isArray()) return songs;
    songs.reserve(tracks.size());
    for(size_t i = 0; i < tracks.size(); i++) {
        const JsonValue &item = tracks[i];
        if(!item.isObject()) continue;

        std::string artists;
        auto append_artists = [&artists](const JsonValue &list) {
            if(!list.isArray()) return;
            for(size_t j = 0; j < list.size(); j++) {
                const std::string name = list[j]["name"].asString();
                if(name.empty()) continue;
                if(!artists.empty()) artists += "/";
                artists += name;
            }
        };
        append_artists(item["artists"]);
        append_artists(item["ar"]);

        std::string album = item["album"]["name"].asString();
        if(album.empty()) album = item["al"]["name"].asString();
        std::string cover = item["album"]["picUrl"].asString();
        if(cover.empty()) cover = item["al"]["picUrl"].asString();

        int64_t duration = json_int64(item["duration"]);
        if(duration == 0) duration = json_int64(item["dt"]);

        Song song;
        song.id = json_int64(item["id"]);
        song.name = item["name"].asString();
        song.artists = artists;
        song.album = album;
        song.duration_ms = (int)std::min<int64_t>(duration, INT32_MAX);
        song.cover_url = cover;
        songs.push_back(std::move(song));
    }
    return songs;
}

std::vector<SongComment> comments_from_api(const JsonValue &items) {
    std::vector<SongComment> comments;
    if(!items.isArray()) return comments;
    comments.reserve(items.size());
    for(size_t i = 0; i < items.size(); i++) {
        const JsonValue &item = items[i];
        if(!item.isObject()) continue;
        SongComment comment;
        comment.user = item["user"]["nickname"].asString();
        comment.content = item["content"].asString();
        comment.liked_count = item["likedCount"].asInt();
        const int64_t when = json_int64(item["time"]);
        if(when > 0) comment.time_ms = when;
        comments.push_back(std::move(comment));
    }
    return comments;
}

std::vector<Playlist> playlists_from_items(const JsonValue &items, int limit) {
    std::vector<Playlist> playlists;
    if(!items.isArray()) return playlists;
    size_t count = items.size();
    if(limit > 0 && (size_t)limit < count) count = (size_t)limit;
    playlists.reserve(count);
    for(size_t i = 0; i < count; i++) {
        const JsonValue &item = items[i];
        if(!item.isObject()) continue;
        Playlist playlist;
        playlist.id = json_int64(item["id"]);
        playlist.name = item["name"].asString();
        playlist.track_count = item["trackCount"].asInt();
        playlist.special_type = item["specialType"].asInt();
        playlists.push_back(std::move(playlist));
    }
    return playlists;
}

}  // namespace

CloudApi::CloudApi(std::string base) : base_(std::move(base)) {
    // 和 Go 版的 strings.TrimRight(TrimSpace(base), "/") 等价。
    while(!base_.empty() && (base_.back() == '/' || base_.back() == ' ' || base_.back() == '\t' ||
                             base_.back() == '\n' || base_.back() == '\r'))
        base_.pop_back();
    size_t start = 0;
    while(start < base_.size() &&
          (base_[start] == ' ' || base_[start] == '\t' || base_[start] == '\n' || base_[start] == '\r'))
        start++;
    if(start > 0) base_.erase(0, start);
    if(base_.empty()) base_ = "https://music.163.com";
}

void CloudApi::set_cookie(const std::string &cookie) { cookie_ = cookie; }

std::string CloudApi::csrf_token() const {
    size_t pos = 0;
    while(pos <= cookie_.size()) {
        const size_t semi = cookie_.find(';', pos);
        std::string part = cookie_.substr(pos, semi == std::string::npos ? std::string::npos : semi - pos);
        const size_t begin = part.find_first_not_of(" \t");
        if(begin != std::string::npos) part.erase(0, begin);
        const size_t end = part.find_last_not_of(" \t");
        if(end != std::string::npos) part.erase(end + 1);
        if(part.rfind("__csrf=", 0) == 0) return part.substr(7);
        if(semi == std::string::npos) break;
        pos = semi + 1;
    }
    return std::string();
}

bool CloudApi::post_weapi(const std::string &path, const JsonValue &data, JsonValue &payload,
                          std::string &err, const std::string &cookie_override) {
    const std::string &request_cookie = cookie_override.empty() ? cookie_ : cookie_override;
    std::string params;
    std::string enc_sec_key;
    if(!weapi_encrypt(data.serialize(), params, enc_sec_key)) {
        err = "加密失败";
        return false;
    }
    const std::string form =
        "encSecKey=" + url_encode(enc_sec_key) + "&params=" + url_encode(params);
    const std::string endpoint = base_ + path;

    std::string last_err = "请求失败";
    for(int attempt = 0; attempt < kMaxAttempts; attempt++) {
        const HttpResponse res = http_post_form(endpoint, form, request_cookie);
        if(!res.ok) {
            last_err = res.error.empty() ? "请求失败" : res.error;
        } else if(res.status < 200 || res.status >= 300) {
            char buf[32];
            snprintf(buf, sizeof(buf), "HTTP %d: ", res.status);
            last_err = std::string(buf) + compact_body(res.body);
            if(!retryable_status(res.status)) {
                err = last_err;
                return false;
            }
        } else {
            const std::string merged = merge_cookies(cookie_, res.cookies);
            if(!merged.empty()) cookie_ = merged;

            // 字段名对不上时,看格式化后的错误信息猜不出来源。NETEASE_TRACE_HTTP=1
            // 把原始响应体打出来。
            if(getenv("NETEASE_TRACE_HTTP"))
                fprintf(stderr, "[weapi %s] %s\n", path.c_str(), res.body.c_str());

            JsonValue parsed = JsonValue::parse(res.body);
            // parse() 失败时只会给出 Null,分不出「解析炸了」和「服务器就返回 null」。
            // 顶层不是对象一律当解析失败 —— 网易云的 weapi 响应永远是对象,这一条能把
            // 截断的响应体、错误页 HTML 全挡在外面,而不是当成 code=0 的「成功」。
            if(!parsed.isObject()) {
                err = "响应解析失败: " + compact_body(res.body);
                return false;
            }
            payload = std::move(parsed);
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds((attempt + 1) * 350));
    }
    err = last_err;
    return false;
}

bool CloudApi::account(UserProfile &out, std::string &err) {
    JsonValue data = JsonValue::object();
    JsonValue payload;
    // 读 payload 一律走这个 const 引用:非 const 的 operator[] 找不到键时会
    // 凭空建一个出来,悄悄改写对象。
    const JsonValue &r = payload;
    if(!post_weapi("/weapi/nuser/account/get", data, payload, err)) return false;
    const JsonValue &profile = r["profile"];
    const int64_t uid = json_int64(profile["userId"]);
    if(!profile.isObject() || uid == 0) {
        err = "未登录";
        return false;
    }
    out.id = uid;
    out.nickname = profile["nickname"].asString();
    return true;
}

bool CloudApi::send_login_captcha(const std::string &phone, std::string &err) {
    JsonValue data = JsonValue::object();
    data.set("cellphone", JsonValue(phone));
    data.set("ctcode", JsonValue("86"));
    JsonValue payload;
    // 读 payload 一律走这个 const 引用:非 const 的 operator[] 找不到键时会
    // 凭空建一个出来,悄悄改写对象。
    const JsonValue &r = payload;
    if(!post_weapi("/weapi/sms/captcha/sent", data, payload, err)) return false;
    return check_api_code("发送验证码", r["code"].asInt(), r["msg"].asString(), err);
}

bool CloudApi::login_cellphone(const std::string &phone, const std::string &captcha,
                               UserProfile &out, std::string &err) {
    JsonValue data = JsonValue::object();
    data.set("phone", JsonValue(phone));
    data.set("countrycode", JsonValue("86"));
    data.set("captcha", JsonValue(captcha));
    data.set("rememberLogin", JsonValue("true"));
    JsonValue payload;
    // 读 payload 一律走这个 const 引用:非 const 的 operator[] 找不到键时会
    // 凭空建一个出来,悄悄改写对象。
    const JsonValue &r = payload;
    if(!post_weapi("/weapi/login/cellphone", data, payload, err)) return false;

    std::string message = r["msg"].asString();
    if(message.empty()) message = r["message"].asString();
    if(!check_api_code("登录", r["code"].asInt(), message, err)) return false;

    const JsonValue &profile = r["profile"];
    if(profile.isObject()) {
        out.id = json_int64(profile["userId"]);
        out.nickname = profile["nickname"].asString();
    }
    return true;
}

bool CloudApi::user_playlists(int64_t uid, int limit, std::vector<Playlist> &out, std::string &err) {
    JsonValue data = JsonValue::object();
    data.set("uid", JsonValue(std::to_string(uid)));
    data.set("limit", JsonValue(limit));
    data.set("offset", JsonValue(0));
    data.set("csrf_token", JsonValue(csrf_token()));
    JsonValue payload;
    // 读 payload 一律走这个 const 引用:非 const 的 operator[] 找不到键时会
    // 凭空建一个出来,悄悄改写对象。
    const JsonValue &r = payload;
    if(!post_weapi("/weapi/user/playlist", data, payload, err)) return false;
    if(!check_api_code("歌单", r["code"].asInt(), r["msg"].asString(), err)) return false;
    out = playlists_from_items(r["playlist"], 0);
    return true;
}

bool CloudApi::playlist_songs(int64_t id, std::vector<Song> &out, std::string &err) {
    JsonValue data = JsonValue::object();
    data.set("id", JsonValue(std::to_string(id)));
    data.set("n", JsonValue(1000));
    data.set("s", JsonValue(8));
    data.set("csrf_token", JsonValue(csrf_token()));
    JsonValue payload;
    // 读 payload 一律走这个 const 引用:非 const 的 operator[] 找不到键时会
    // 凭空建一个出来,悄悄改写对象。
    const JsonValue &r = payload;
    if(!post_weapi("/weapi/v6/playlist/detail", data, payload, err)) return false;
    if(!check_api_code("歌单歌曲", r["code"].asInt(), r["msg"].asString(), err))
        return false;
    const JsonValue &tracks = r["result"]["tracks"];
    if(tracks.isArray() && tracks.size() > 0) {
        out = songs_from_tracks(tracks);
        return true;
    }
    out = songs_from_tracks(r["playlist"]["tracks"]);
    return true;
}

bool CloudApi::recommend_playlists(int limit, std::vector<Playlist> &out, std::string &err) {
    JsonValue data = JsonValue::object();
    data.set("csrf_token", JsonValue(csrf_token()));
    JsonValue payload;
    // 读 payload 一律走这个 const 引用:非 const 的 operator[] 找不到键时会
    // 凭空建一个出来,悄悄改写对象。
    const JsonValue &r = payload;
    if(!post_weapi("/weapi/v1/discovery/recommend/resource", data, payload, err)) return false;
    if(!check_api_code("推荐歌单", r["code"].asInt(), r["msg"].asString(), err))
        return false;
    out = playlists_from_items(r["recommend"], limit);
    return true;
}

bool CloudApi::daily_songs(int limit, std::vector<Song> &out, std::string &err) {
    JsonValue data = JsonValue::object();
    data.set("afresh", JsonValue(false));
    data.set("csrf_token", JsonValue(csrf_token()));
    JsonValue payload;
    // 读 payload 一律走这个 const 引用:非 const 的 operator[] 找不到键时会
    // 凭空建一个出来,悄悄改写对象。
    const JsonValue &r = payload;
    if(!post_weapi("/weapi/v3/discovery/recommend/songs", data, payload, err)) return false;
    if(!check_api_code("每日推荐", r["code"].asInt(), r["msg"].asString(), err))
        return false;
    const JsonValue &recommend = r["recommend"];
    std::vector<Song> songs;
    if(recommend.isArray() && recommend.size() > 0)
        songs = songs_from_tracks(recommend);
    else
        songs = songs_from_tracks(r["data"]["dailySongs"]);
    if(limit > 0 && (size_t)limit < songs.size()) songs.resize((size_t)limit);
    out = std::move(songs);
    return true;
}

bool CloudApi::search(const std::string &keywords, int limit, std::vector<Song> &out,
                      std::string &err) {
    JsonValue data = JsonValue::object();
    data.set("s", JsonValue(keywords));
    data.set("type", JsonValue(1));
    data.set("limit", JsonValue(limit));
    data.set("offset", JsonValue(0));
    data.set("total", JsonValue(true));
    data.set("csrf_token", JsonValue(csrf_token()));
    JsonValue payload;
    // 读 payload 一律走这个 const 引用:非 const 的 operator[] 找不到键时会
    // 凭空建一个出来,悄悄改写对象。
    const JsonValue &r = payload;
    if(!post_weapi("/weapi/search/get", data, payload, err)) return false;
    if(!check_api_code("搜索", r["code"].asInt(), r["msg"].asString(), err)) return false;
    out = songs_from_tracks(r["result"]["songs"]);
    return true;
}

bool CloudApi::search_playlists(const std::string &keywords, int limit,
                                std::vector<Playlist> &out, std::string &err) {
    JsonValue data = JsonValue::object();
    data.set("s", JsonValue(keywords));
    data.set("type", JsonValue(1000));
    data.set("limit", JsonValue(limit));
    data.set("offset", JsonValue(0));
    data.set("total", JsonValue(true));
    data.set("csrf_token", JsonValue(csrf_token()));
    JsonValue payload;
    const JsonValue &r = payload;
    if(!post_weapi("/weapi/search/get", data, payload, err)) return false;
    if(!check_api_code("搜索歌单", r["code"].asInt(), r["msg"].asString(), err)) return false;
    out = playlists_from_items(r["result"]["playlists"], limit);
    return true;
}

bool CloudApi::hot_search(std::vector<std::string> &out, std::string &err) {
    JsonValue data = JsonValue::object();
    data.set("type", JsonValue(1111));
    data.set("csrf_token", JsonValue(csrf_token()));
    JsonValue payload;
    // 读 payload 一律走这个 const 引用:非 const 的 operator[] 找不到键时会
    // 凭空建一个出来,悄悄改写对象。
    const JsonValue &r = payload;
    if(!post_weapi("/weapi/search/hot", data, payload, err)) return false;
    if(!check_api_code("热搜", r["code"].asInt(), r["msg"].asString(), err)) return false;
    out.clear();
    const JsonValue &hots = r["result"]["hots"];
    if(!hots.isArray()) return true;
    out.reserve(hots.size());
    for(size_t i = 0; i < hots.size(); i++) {
        const std::string first = hots[i]["first"].asString();
        if(!first.empty()) out.push_back(first);
    }
    return true;
}

bool CloudApi::song_comments(int64_t id, int limit, std::vector<SongComment> &out, std::string &err) {
    return resource_comments("歌曲评论", "R_SO_4_" + std::to_string(id), limit, out, err);
}

bool CloudApi::playlist_comments(int64_t id, int limit, std::vector<SongComment> &out,
                                 std::string &err) {
    return resource_comments("歌单评论", "A_PL_0_" + std::to_string(id), limit, out, err);
}

bool CloudApi::resource_comments(const std::string &action, const std::string &resource_id,
                                 int limit, std::vector<SongComment> &out, std::string &err) {
    if(limit <= 0) limit = 20;
    JsonValue data = JsonValue::object();
    data.set("rid", JsonValue(resource_id));
    data.set("offset", JsonValue(0));
    data.set("total", JsonValue(false));
    data.set("limit", JsonValue(limit));
    data.set("csrf_token", JsonValue(csrf_token()));
    JsonValue payload;
    // 读 payload 一律走这个 const 引用:非 const 的 operator[] 找不到键时会
    // 凭空建一个出来,悄悄改写对象。
    const JsonValue &r = payload;
    if(!post_weapi("/weapi/v1/resource/comments/" + resource_id + "/", data, payload, err))
        return false;
    if(!check_api_code(action, r["code"].asInt(), r["msg"].asString(), err)) return false;

    // 精彩评论在前,再接普通评论 —— 和 Go 版拼的顺序一致。
    std::vector<SongComment> comments = comments_from_api(r["hotComments"]);
    const std::vector<SongComment> normal = comments_from_api(r["comments"]);
    comments.insert(comments.end(), normal.begin(), normal.end());
    if((size_t)limit < comments.size()) comments.resize((size_t)limit);
    out = std::move(comments);
    return true;
}

bool CloudApi::song_url(int64_t id, int br, std::string &url, int &duration_ms, std::string &err) {
    JsonValue ids = JsonValue::array();
    ids.pushBack(JsonValue((double)id));
    JsonValue data = JsonValue::object();
    data.set("ids", ids);
    data.set("br", JsonValue(br));
    data.set("csrf_token", JsonValue(csrf_token()));
    JsonValue payload;
    // 读 payload 一律走这个 const 引用:非 const 的 operator[] 找不到键时会
    // 凭空建一个出来,悄悄改写对象。
    const JsonValue &r = payload;
    if(!post_weapi("/weapi/song/enhance/player/url", data, payload, err)) return false;
    if(!check_api_code("播放链接", r["code"].asInt(), r["msg"].asString(), err))
        return false;
    const JsonValue &list = r["data"];
    if(!list.isArray() || list.size() == 0 || list[0]["url"].asString().empty()) {
        err = "没有可播放链接";
        return false;
    }
    url = list[0]["url"].asString();
    duration_ms = (int)std::min<int64_t>(json_int64(list[0]["time"]), INT32_MAX);
    return true;
}

bool CloudApi::lyrics(int64_t id, std::vector<LyricLine> &out, std::string &err) {
    JsonValue data = JsonValue::object();
    data.set("id", JsonValue(std::to_string(id)));
    data.set("os", JsonValue("linux"));
    data.set("lv", JsonValue(-1));
    data.set("kv", JsonValue(-1));
    data.set("tv", JsonValue(-1));
    data.set("csrf_token", JsonValue(csrf_token()));
    JsonValue payload;
    // 读 payload 一律走这个 const 引用:非 const 的 operator[] 找不到键时会
    // 凭空建一个出来,悄悄改写对象。
    const JsonValue &r = payload;
    if(!post_weapi("/weapi/song/lyric", data, payload, err)) return false;
    if(!check_api_code("歌词", r["code"].asInt(), r["msg"].asString(), err)) return false;

    std::vector<LyricLine> lines = parse_lyrics(r["lrc"]["lyric"].asString());
    if(lines.empty()) lines = parse_lyrics(r["tlyric"]["lyric"].asString());
    out = std::move(lines);
    return true;
}

// 喜欢/取消喜欢。网易云的「喜欢」就是把歌放进「我喜欢的音乐」那个歌单,而这个
// 接口走的是电台那套 itemBased 推荐 —— alg/time 两个参数照抄网页端,少一个就
// 会当成「我的电台」那条算法处理。
bool CloudApi::like_song(int64_t id, bool like, std::string &err) {
    JsonValue data = JsonValue::object();
    data.set("alg", JsonValue("itembased"));
    data.set("trackId", JsonValue(std::to_string(id)));
    data.set("like", JsonValue(like));
    data.set("time", JsonValue("3"));
    data.set("csrf_token", JsonValue(csrf_token()));
    JsonValue payload;
    // 读 payload 一律走这个 const 引用:非 const 的 operator[] 找不到键时会
    // 凭空建一个出来,悄悄改写对象。
    const JsonValue &r = payload;
    if(!post_weapi("/weapi/radio/like", data, payload, err, with_pc_client_cookie(cookie_)))
        return false;
    return check_api_code(like ? "喜欢" : "取消喜欢", r["code"].asInt(), r["msg"].asString(),
                          err);
}

// 「我喜欢的音乐」里所有歌的 ID。接口按 uid 返回一整张 ids 表,一次拉完 ——
// 界面只需要知道「这首在不在里面」,不要歌名那些。
bool CloudApi::liked_songs(int64_t uid, std::vector<int64_t> &out, std::string &err) {
    JsonValue data = JsonValue::object();
    data.set("uid", JsonValue(std::to_string(uid)));
    data.set("limit", JsonValue(2000));
    data.set("offset", JsonValue(0));
    data.set("csrf_token", JsonValue(csrf_token()));
    JsonValue payload;
    // 读 payload 一律走这个 const 引用:非 const 的 operator[] 找不到键时会
    // 凭空建一个出来,悄悄改写对象。
    const JsonValue &r = payload;
    if(!post_weapi("/weapi/song/like/get", data, payload, err)) return false;
    if(!check_api_code("喜欢列表", r["code"].asInt(), r["msg"].asString(), err)) return false;

    std::vector<int64_t> ids;
    const JsonValue &raw = r["ids"];
    if(raw.isArray()) {
        ids.reserve(raw.size());
        for(const JsonValue &id : raw.elements) {
            const int64_t value = json_int64(id);
            if(value != 0) ids.push_back(value);
        }
    }
    out = std::move(ids);
    return true;
}

// 私人FM:/weapi/v1/radio/get。一次就三五首,「接着上一批往下推」是服务端按会话
// 记的,所以想续批再调一次就行,不用额外传参。返回的歌曲对象走的是老字段名
// (artists/album/duration),songs_from_tracks 两边都认。
bool CloudApi::personal_fm(std::vector<Song> &out, std::string &err) {
    JsonValue data = JsonValue::object();
    data.set("csrf_token", JsonValue(csrf_token()));
    JsonValue payload;
    // 读 payload 一律走这个 const 引用:非 const 的 operator[] 找不到键时会
    // 凭空建一个出来,悄悄改写对象。
    const JsonValue &r = payload;
    if(!post_weapi("/weapi/v1/radio/get", data, payload, err)) return false;
    if(!check_api_code("私人FM", r["code"].asInt(), r["msg"].asString(), err)) return false;
    out = songs_from_tracks(r["data"]);
    return true;
}

// 相似歌曲:/weapi/v1/discovery/simiSong。参数是 songid(全小写),不是 songId。
bool CloudApi::similar_songs(int64_t song_id, std::vector<Song> &out, std::string &err) {
    JsonValue data = JsonValue::object();
    data.set("songid", JsonValue(std::to_string(song_id)));
    data.set("limit", JsonValue(50));
    data.set("offset", JsonValue(0));
    data.set("csrf_token", JsonValue(csrf_token()));
    JsonValue payload;
    // 读 payload 一律走这个 const 引用:非 const 的 operator[] 找不到键时会
    // 凭空建一个出来,悄悄改写对象。
    const JsonValue &r = payload;
    if(!post_weapi("/weapi/v1/discovery/simiSong", data, payload, err)) return false;
    if(!check_api_code("相似歌曲", r["code"].asInt(), r["msg"].asString(), err)) return false;
    std::vector<Song> songs = songs_from_tracks(r["songs"]);
    if(songs.empty()) songs = songs_from_tracks(r["data"]);
    out = std::move(songs);
    return true;
}

// 心动模式:/weapi/playmode/intelligence/list。id 是种子歌,pid 是种子歌单 ——
// 这个组合就是 App 里「我喜欢的音乐 心动模式」那一屏。sid 是要从哪首开始,
// 和 id 一样就行。返回体里歌曲在 data 数组上。
bool CloudApi::heartbeat_songs(int64_t seed_song_id, int64_t liked_playlist_id,
                               std::vector<Song> &out, std::string &err) {
    JsonValue data = JsonValue::object();
    data.set("id", JsonValue(std::to_string(seed_song_id)));
    data.set("pid", JsonValue(std::to_string(liked_playlist_id)));
    data.set("sid", JsonValue(std::to_string(seed_song_id)));
    data.set("csrf_token", JsonValue(csrf_token()));
    JsonValue payload;
    // 读 payload 一律走这个 const 引用:非 const 的 operator[] 找不到键时会
    // 凭空建一个出来,悄悄改写对象。
    const JsonValue &r = payload;
    if(!post_weapi("/weapi/playmode/intelligence/list", data, payload, err)) return false;
    if(!check_api_code("心动模式", r["code"].asInt(), r["msg"].asString(), err)) return false;
    std::vector<Song> songs = songs_from_tracks(r["data"]);
    if(songs.empty()) songs = songs_from_tracks(r["songs"]);
    out = std::move(songs);
    return true;
}
