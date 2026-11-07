#include "app.h"

#include "api.h"
#include "battery.h"
#include "controls.h"
#include "cover.h"
#include "download.h"
#include "json_parser.h"
#include "typix_ime.h"
#include "key_codes.h"
#include "media.h"
#include "network.h"
#include "player.h"
#include "record.h"
#include "safe_file.h"
#include "state.h"
#include "store.h"
#include "theme.h"
#include "ui.h"
#include "util.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <functional>
#include <limits.h>
#include <mutex>
#include <string>
#include <sys/types.h>
#include <thread>
#include <unistd.h>
#include <vector>

// 菜单项 —— 和 Go 版的 menuItems 一字不差,顺序也别动:handle_menu_key 按下标分派。
const char *const kMenuItems[] = {
    "手机号登录", "登录状态", "我的歌单", "每日歌曲", "推荐歌单", "搜索歌曲",
    "搜索歌单",   "热搜",     "当前队列", "下载队列", "本地音乐", "设置",
    // 推荐这三项是这边新加的,只能往后排 —— 上面那些下标 handle_menu_key 是按
    // 值分派的,一个都不能动。
    "猜你喜欢", "心动模式", "相似歌曲",
};
const int kMenuCount = (int)(sizeof(kMenuItems) / sizeof(kMenuItems[0]));

// ── 主线程闭包队列 ───────────────────────────────────────────────────────────

static std::mutex g_queue_mutex;
static std::deque<std::function<void()>> g_queue;

void app_post(std::function<void()> fn) {
    std::lock_guard<std::mutex> lock(g_queue_mutex);
    g_queue.push_back(std::move(fn));
}

static void drain_queue() {
    for(;;) {
        std::function<void()> fn;
        {
            std::lock_guard<std::mutex> lock(g_queue_mutex);
            if(g_queue.empty()) return;
            fn = std::move(g_queue.front());
            g_queue.pop_front();
        }
        fn();
    }
}

// 阻塞的活都丢到这条线程上再 post 回来。Go 版是 go func(){};这里只是把语法换掉,
// 语义一样:工作线程绝不碰 LVGL、也绝不碰 g_state,结果装进闭包带回主线程。
template <typename Fn> static void run_async(Fn fn) { std::thread(std::move(fn)).detach(); }

uint32_t app_now_ms() {
    return (uint32_t)std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// ── 路径 ─────────────────────────────────────────────────────────────────────

namespace {

struct Paths {
    std::string cookie;
    std::string settings;
    std::string queue;
    std::string downloads;
    std::string volume;
    std::string battery;
    std::string music_dir;
    std::string download_dir;
    // 播放缓存。原版是 ffplay 直接从 URL 边下边播,什么都不留;这里必须先落盘,
    // 单独放一处,清缓存时和下载目录一起扫。
    std::string play_cache;
    std::string api_base;
    // 后台播放交接:后台进程的 pid 和它停在哪儿(歌序号 + 毫秒)。
    std::string bg_pid;
    std::string bg_state;
    bool offline_forced = false;
};

Paths g_paths;

std::string env_or(const char *name, const std::string &fallback) {
    const char *value = getenv(name);
    if(value == nullptr) return fallback;
    std::string text = value;
    size_t begin = 0;
    while(begin < text.size() && (text[begin] == ' ' || text[begin] == '\t')) begin++;
    size_t end = text.size();
    while(end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t')) end--;
    text = text.substr(begin, end - begin);
    return text.empty() ? fallback : text;
}

void init_paths() {
    const std::string home = home_dir();
    const std::string store = home + "/.netease-music";
    g_paths.cookie = env_or("NETEASE_COOKIE", store + "/cookie.txt");
    g_paths.settings = env_or("NETEASE_SETTINGS", store + "/settings.json");
    g_paths.queue = env_or("NETEASE_QUEUE", store + "/queue.json");
    g_paths.downloads = env_or("NETEASE_DOWNLOADS", store + "/downloads.json");
    g_paths.volume = env_or("NETEASE_VOLUME", store + "/volume.json");
    g_paths.battery = env_or("NETEASE_BATTERY", "/sys/class/power_supply/stc3117-battery/capacity");
    // 原版落在 /storage/mtp 的 MTP 分区上;TypixDeck 没有 MTP,搬到家目录。
    g_paths.music_dir = env_or("NETEASE_MUSIC_DIR", home + "/Music");
    g_paths.download_dir = env_or("NETEASE_DOWNLOAD_DIR", home + "/Music/Netease");
    g_paths.play_cache = env_or("NETEASE_PLAY_CACHE", store + "/cache");
    g_paths.api_base = env_or("NETEASE_API", "https://music.163.com");
    g_paths.bg_pid = env_or("NETEASE_BG_PID", store + "/bg.pid");
    g_paths.bg_state = env_or("NETEASE_BG_STATE", store + "/bg_state.json");
}

}  // namespace

// ── 状态 ─────────────────────────────────────────────────────────────────────

static AppState g_state;
static CloudApi *g_api = nullptr;
static std::mutex g_api_mutex;  // cookie 归 CloudApi 自己改,请求串行化最省事
static bool g_quit = false;
static bool g_dirty = true;
static std::string g_ime_sig;
static uint32_t g_battery_checked_ms = 0;
static uint32_t g_online_checked_ms = 0;
static int g_drawn_progress = 0;
static int g_lyric_active = -1;
static uint64_t g_play_generation = 0;
static uint64_t g_lyrics_generation = 0;
static uint64_t g_cover_generation = 0;
static uint64_t g_local_generation = 0;
static uint64_t g_cache_clear_generation = 0;
static int g_queued_failure_attempts = 0;

void app_invalidate() { g_dirty = true; }

// 提示条闪一下的时长。够把一句中文读完,又不至于让底部那排按键提示缺席太久。
constexpr uint32_t kNoticeFlashMs = 2000;

void app_notice(const std::string &text) {
    g_state.notice.assign(text);
    // 原话留一份:到点时只有提示条还显示着这句才收 —— 期间被别的话顶掉了(比如
    // 「已喜欢」亮出来之后接口报错),那已经不是我们这句了,替人家收掉就成了
    // 「错误一闪而没」。
    g_state.notice_until_text = g_state.notice;
    g_state.notice_until_ms = text.empty() ? 0 : app_now_ms() + kNoticeFlashMs;
    g_dirty = true;
}

void app_progress(const std::string &text) {
    g_state.notice.assign(text);
    g_state.notice_until_ms = 0;  // 挂着,等这次操作给出结果
    g_state.notice_until_text.clear();
    g_dirty = true;
}

static void save_queue_state() {
    std::string err;
    if(!save_queue(g_paths.queue, g_state.queue, g_state.current, err))
        app_notice("列表保存失败: " + err);
}

// ── 联网状态 ─────────────────────────────────────────────────────────────────

static bool probe_online() {
    if(network_available()) {
        if(!g_state.online) {
            g_state.online = true;
            downloader::kick();  // 断网时停下的下载,联网了就接着做
        }
        return true;
    }
    g_state.online = false;
    return false;
}

// require_online 比 probe_online 多做一件事:告诉用户为什么这个动作做不了。
static bool require_online() {
    if(probe_online()) return true;
    app_notice(kErrOffline);
    return false;
}

// ── 喜欢 ─────────────────────────────────────────────────────────────────────

static bool song_liked(int64_t id) {
    for(int64_t value : g_state.liked_ids)
        if(value == id) return true;
    return false;
}

// 本地那张 ID 表增删一首。接口那边成败另说 —— 这是给乐观更新用的。
static void set_liked(int64_t id, bool liked) {
    std::vector<int64_t> &ids = g_state.liked_ids;
    ids.erase(std::remove(ids.begin(), ids.end(), id), ids.end());
    if(liked) ids.push_back(id);
    g_state.liked_known = true;
}

// 整张「我喜欢的音乐」拉一次。只在登录成功后调 —— 之后按 l 就在本地增删,
// 不必每切一首歌都问一遍接口。取不回来就当不知道,心保持暗的。
static void load_liked_songs() {
    if(!require_online()) return;
    const int64_t uid = g_state.profile.id;
    if(uid == 0) return;
    run_async([uid] {
        std::vector<int64_t> ids;
        std::string err;
        bool ok = false;
        {
            std::lock_guard<std::mutex> lock(g_api_mutex);
            ok = g_api->liked_songs(uid, ids, err);
        }
        app_post([ok, ids] {
            if(!ok) return;
            g_state.liked_ids = ids;
            g_state.liked_known = true;
            app_invalidate();
        });
    });
}

// l:喜欢/取消喜欢正在放的这首。心先就地亮/灭(乐观更新,按键立刻有反应),
// 接口那边失败了再翻回去,把原因写到提示条上。
static void toggle_like() {
    const Song &song = g_state.current_song;
    if(song.id == 0) {
        app_notice(song.local ? "本地歌曲不能喜欢" : "没有正在播放的歌曲");
        app_invalidate();
        return;
    }
    if(!require_online()) {
        app_invalidate();
        return;
    }
    if(!g_state.logged_in) {
        app_notice("登录后才能喜欢歌曲");
        app_invalidate();
        return;
    }

    const int64_t id = song.id;
    const bool like = !song_liked(id);
    set_liked(id, like);
    app_notice(like ? "已喜欢" : "已取消喜欢");

    run_async([id, like] {
        std::string err;
        bool ok = false;
        {
            std::lock_guard<std::mutex> lock(g_api_mutex);
            ok = g_api->like_song(id, like, err);
        }
        app_post([id, like, ok, err] {
            if(ok) return;
            set_liked(id, !like);  // 翻回按下之前的样子
            app_notice((like ? "喜欢失败: " : "取消喜欢失败: ") + err);
            app_invalidate();
        });
    });
}

// ── 后台取数据 ───────────────────────────────────────────────────────────────

static void load_account() {
    if(!require_online()) {
        g_state.logged_in = false;
        g_state.liked_ids.clear();
        g_state.liked_known = false;
        return;
    }
    g_state.loading = true;
    app_progress("读取账号...");
    app_invalidate();
    run_async([] {
        UserProfile profile;
        std::string err;
        bool ok = false;
        {
            std::lock_guard<std::mutex> lock(g_api_mutex);
            ok = g_api->account(profile, err);
        }
        app_post([ok, profile] {
            g_state.loading = false;
            if(!ok) {
                g_state.logged_in = false;
                g_state.liked_ids.clear();
                g_state.liked_known = false;
                app_notice("未登录: 设置 cookie.txt");
            } else {
                g_state.profile = profile;
                g_state.logged_in = true;
                app_notice("已登录: " + profile.nickname);
                load_liked_songs();
            }
            app_invalidate();
        });
    });
}

static void run_search() {
    if(!require_online()) return;
    const std::string query = g_state.query;
    if(query.empty()) {
        app_notice("输入关键词后按 Enter 搜索");
        app_invalidate();
        return;
    }
    g_state.loading = true;
    app_progress("搜索中...");
    app_invalidate();
    run_async([query] {
        std::vector<Song> songs;
        std::string err;
        bool ok = false;
        {
            std::lock_guard<std::mutex> lock(g_api_mutex);
            ok = g_api->search(query, 20, songs, err);
        }
        app_post([ok, songs, err] {
            g_state.loading = false;
            if(!ok) {
                app_notice("搜索失败: " + err);
            } else {
                g_state.results = songs;
                g_state.selected = 0;
                app_notice(songs.empty() ? "没有结果" : "");
            }
            app_invalidate();
        });
    });
}

static void run_playlist_search() {
    if(!require_online()) return;
    const std::string query = g_state.query;
    if(query.empty()) {
        app_notice("输入关键词后按 Enter 搜索");
        app_invalidate();
        return;
    }
    g_state.loading = true;
    app_progress("搜索歌单中...");
    app_invalidate();
    run_async([query] {
        std::vector<Playlist> playlists;
        std::string err;
        bool ok = false;
        {
            std::lock_guard<std::mutex> lock(g_api_mutex);
            ok = g_api->search_playlists(query, 20, playlists, err);
        }
        app_post([ok, playlists, err] {
            g_state.loading = false;
            if(!ok) {
                app_notice("搜索歌单失败: " + err);
            } else {
                g_state.playlist_search_results = playlists;
                g_state.selected = 0;
                // 有结果就把焦点交给列表，方向键可以直接选；没结果留在搜索框继续改。
                g_state.playlist_search_list_focus = !playlists.empty();
                app_notice(playlists.empty() ? "没有结果" : "");
            }
            app_invalidate();
        });
    });
}

static void load_hot_search() {
    if(!require_online()) return;
    g_state.loading = true;
    app_progress("读取热搜...");
    app_invalidate();
    run_async([] {
        std::vector<std::string> keywords;
        std::string err;
        bool ok = false;
        {
            std::lock_guard<std::mutex> lock(g_api_mutex);
            ok = g_api->hot_search(keywords, err);
        }
        app_post([ok, keywords, err] {
            g_state.loading = false;
            if(!ok) {
                app_notice(err);
            } else {
                g_state.hot_keywords = keywords;
                g_state.selected = 0;
                g_state.mode = ViewMode::HotSearch;
                app_notice(keywords.empty() ? "热搜为空" : "");
            }
            app_invalidate();
        });
    });
}

static void send_login_code() {
    if(!require_online()) return;
    const std::string phone = g_state.login_phone;
    if(phone.empty()) {
        app_notice("请输入手机号");
        app_invalidate();
        return;
    }
    g_state.loading = true;
    app_progress("发送验证码...");
    app_invalidate();
    run_async([phone] {
        std::string err;
        bool ok = false;
        {
            std::lock_guard<std::mutex> lock(g_api_mutex);
            ok = g_api->send_login_captcha(phone, err);
        }
        app_post([ok, err] {
            g_state.loading = false;
            if(!ok) app_notice(err);
            else {
                app_notice("验证码已发送");
                g_state.sms_until_ms = app_now_ms() + 60000;
            }
            app_invalidate();
        });
    });
}

static void login_with_captcha() {
    if(!require_online()) return;
    const std::string phone = g_state.login_phone;
    const std::string captcha = g_state.login_captcha;
    if(phone.empty() || captcha.empty()) {
        app_notice("请输入手机号和验证码");
        app_invalidate();
        return;
    }
    g_state.loading = true;
    app_progress("登录中...");
    app_invalidate();
    run_async([phone, captcha] {
        UserProfile profile;
        std::string err;
        bool ok = false;
        {
            std::lock_guard<std::mutex> lock(g_api_mutex);
            ok = g_api->login_cellphone(phone, captcha, profile, err);
        }
        // 登录成功后的 cookie 已经在 CloudApi 里并进去了(decodeResponse 那一步),
        // 这里只负责把它落盘,下次启动才不用重新登录。
        std::string cookie;
        if(ok) {
            std::lock_guard<std::mutex> lock(g_api_mutex);
            cookie = g_api->cookie();
        }
        app_post([ok, profile, err, cookie] {
            g_state.loading = false;
            if(!ok) {
                g_state.logged_in = false;
                app_notice(err);
                app_invalidate();
                return;
            }
            if(!cookie.empty()) {
                if(!safe_write_file(g_paths.cookie, cookie + "\n"))
                    app_notice("登录成功, Cookie保存失败");
            }
            if(profile.id != 0) {
                g_state.profile = profile;
                g_state.logged_in = true;
                app_notice("已登录: " + profile.nickname);
                g_state.mode = ViewMode::Menu;
                load_liked_songs();
                app_invalidate();
                return;
            }
            app_invalidate();
            load_account();
        });
    });
}

static void load_playlists() {
    if(!require_online()) return;
    if(!g_state.logged_in) {
        load_account();
        if(!g_state.logged_in) return;
    }
    g_state.loading = true;
    app_progress("读取歌单...");
    app_invalidate();
    const int64_t uid = g_state.profile.id;
    run_async([uid] {
        std::vector<Playlist> playlists;
        std::string err;
        bool ok = false;
        {
            std::lock_guard<std::mutex> lock(g_api_mutex);
            ok = g_api->user_playlists(uid, 30, playlists, err);
        }
        app_post([ok, playlists, err] {
            g_state.loading = false;
            if(!ok) {
                app_notice("歌单失败: " + err);
            } else {
                g_state.playlists = playlists;
                g_state.selected = 0;
                g_state.mode = ViewMode::UserPlaylists;
                g_state.notice.clear();
            }
            app_invalidate();
        });
    });
}

// 歌单 → 歌曲。show 为 true 是「打开歌单」(切视图),false 只把结果交回调用方
// (加入队列 / 直接播放)。
static void fetch_playlist_songs(const Playlist &playlist, bool show, ViewMode back_mode,
                                 std::function<void(std::vector<Song>)> then) {
    if(!require_online()) return;
    g_state.loading = true;
    app_progress("读取歌曲...");
    app_invalidate();
    const Playlist target = playlist;
    run_async([target, show, back_mode, then] {
        std::vector<Song> songs;
        std::string err;
        bool ok = false;
        {
            std::lock_guard<std::mutex> lock(g_api_mutex);
            ok = g_api->playlist_songs(target.id, songs, err);
        }
        app_post([ok, songs, err, target, show, back_mode, then] {
            g_state.loading = false;
            if(!ok) {
                app_notice("歌单失败: " + err);
                app_invalidate();
                return;
            }
            if(show) {
                g_state.playlist_songs = songs;
                g_state.active_playlist_name = target.name;
                g_state.playlist_back_mode = back_mode;
                g_state.selected = 0;
                g_state.mode = ViewMode::PlaylistSongs;
                g_state.notice.clear();
                app_invalidate();
                return;
            }
            then(songs);
        });
    });
}

static void load_daily_songs() {
    if(!require_online()) return;
    if(!g_state.logged_in) {
        load_account();
        if(!g_state.logged_in) return;
    }
    g_state.loading = true;
    app_progress("读取每日推荐...");
    app_invalidate();
    run_async([] {
        std::vector<Song> songs;
        std::string err;
        bool ok = false;
        {
            std::lock_guard<std::mutex> lock(g_api_mutex);
            ok = g_api->daily_songs(30, songs, err);
        }
        app_post([ok, songs, err] {
            g_state.loading = false;
            if(!ok) {
                app_notice("日推失败: " + err);
            } else {
                g_state.daily_songs = songs;
                g_state.selected = 0;
                g_state.mode = ViewMode::DailySongs;
                g_state.notice.clear();
            }
            app_invalidate();
        });
    });
}

static void load_recommend_playlists() {
    if(!require_online()) return;
    if(!g_state.logged_in) {
        load_account();
        if(!g_state.logged_in) return;
    }
    g_state.loading = true;
    app_progress("读取推荐歌单...");
    app_invalidate();
    run_async([] {
        std::vector<Playlist> playlists;
        std::string err;
        bool ok = false;
        {
            std::lock_guard<std::mutex> lock(g_api_mutex);
            ok = g_api->recommend_playlists(30, playlists, err);
        }
        app_post([ok, playlists, err] {
            g_state.loading = false;
            if(!ok) {
                app_notice("推荐失败: " + err);
            } else {
                g_state.recommend_playlists = playlists;
                g_state.selected = 0;
                g_state.mode = ViewMode::RecommendPlaylists;
                g_state.notice.clear();
            }
            app_invalidate();
        });
    });
}

// 「相似歌曲」「心动模式」都是以当前正在放的那首为种子。本地歌没有在线 id,
// 推不了,直接说清楚。
static bool recommend_seed(Song &out) {
    out = g_state.current_song;
    if(out.id == 0 && g_state.current >= 0 && g_state.current < (int)g_state.queue.size())
        out = g_state.queue[g_state.current];
    if(out.id == 0) {
        app_notice("先播一首在线歌曲");
        app_invalidate();
        return false;
    }
    return true;
}

static void load_similar_songs() {
    Song seed;
    if(!recommend_seed(seed)) return;
    if(!require_online()) return;
    g_state.loading = true;
    app_progress("读取相似歌曲...");
    app_invalidate();
    const Song target = seed;
    run_async([target] {
        std::vector<Song> songs;
        std::string err;
        bool ok = false;
        {
            std::lock_guard<std::mutex> lock(g_api_mutex);
            ok = g_api->similar_songs(target.id, songs, err);
        }
        app_post([ok, songs, err, target] {
            g_state.loading = false;
            if(!ok) {
                app_notice("相似歌曲失败: " + err);
            } else {
                g_state.similar_songs = songs;
                g_state.similar_title = "相似歌曲 · " + target.name;
                g_state.selected = 0;
                g_state.mode = ViewMode::SimiSong;
                g_state.notice.clear();
            }
            app_invalidate();
        });
    });
}

// 心动模式的种子歌单固定是「我喜欢的音乐」。它不在手上就去把用户歌单拉一遍,
// 按 specialType == 5 认 —— 这件事只能在后台线程里做,所以整段都在工作线程上。
static void load_heartbeat() {
    Song seed;
    if(!recommend_seed(seed)) return;
    if(!require_online()) return;
    if(!g_state.logged_in) {
        load_account();
        if(!g_state.logged_in) return;
    }
    // g_state.playlists 归主线程写,先拷出来再进工作线程,别跨线程读。
    int64_t liked_pid = 0;
    for(const Playlist &playlist : g_state.playlists)
        if(playlist.special_type == 5) liked_pid = playlist.id;
    const int64_t uid = g_state.profile.id;
    const Song target = seed;

    g_state.loading = true;
    app_progress("读取心动模式...");
    app_invalidate();
    run_async([target, uid, liked_pid] {
        std::vector<Song> songs;
        std::string err;
        bool ok = false;
        {
            std::lock_guard<std::mutex> lock(g_api_mutex);
            int64_t pid = liked_pid;
            if(pid == 0) {
                std::vector<Playlist> mine;
                std::string list_err;
                if(!g_api->user_playlists(uid, 50, mine, list_err)) {
                    err = list_err;
                } else {
                    for(const Playlist &playlist : mine)
                        if(playlist.special_type == 5) { pid = playlist.id; break; }
                }
            }
            if(err.empty()) {
                if(pid == 0) err = "找不到「我喜欢的音乐」歌单";
                else ok = g_api->heartbeat_songs(target.id, pid, songs, err);
            }
        }
        app_post([ok, songs, err, target] {
            g_state.loading = false;
            if(!ok) {
                app_notice("心动模式失败: " + err);
            } else {
                g_state.heartbeat_songs = songs;
                g_state.heartbeat_title = "心动模式 · 来自「" + target.name + "」";
                g_state.selected = 0;
                g_state.mode = ViewMode::Heartbeat;
                g_state.notice.clear();
            }
            app_invalidate();
        });
    });
}

static void show_song_comments(const Song &song) {
    if(song.id == 0 || song.local) {
        app_notice("本地歌曲暂无评论");
        app_invalidate();
        return;
    }
    if(!require_online()) return;
    g_state.loading = true;
    app_progress("读取评论...");
    app_invalidate();
    const Song target = song;
    const ViewMode back = g_state.mode;
    run_async([target, back] {
        std::vector<SongComment> comments;
        std::string err;
        bool ok = false;
        {
            std::lock_guard<std::mutex> lock(g_api_mutex);
            ok = g_api->song_comments(target.id, 20, comments, err);
        }
        app_post([ok, comments, err, target, back] {
            g_state.loading = false;
            if(!ok) {
                app_notice("评论失败: " + err);
            } else {
                g_state.comments = comments;
                g_state.active_comment_title = target.name + " 的评论";
                g_state.comment_back_mode = back;
                g_state.selected = 0;
                g_state.mode = ViewMode::Comments;
                g_state.notice.clear();
            }
            app_invalidate();
        });
    });
}

static void show_playlist_comments(const Playlist &playlist) {
    if(playlist.id == 0) {
        app_notice("没有歌单");
        app_invalidate();
        return;
    }
    if(!require_online()) return;
    g_state.loading = true;
    app_progress("读取评论...");
    app_invalidate();
    const Playlist target = playlist;
    const ViewMode back = g_state.mode;
    run_async([target, back] {
        std::vector<SongComment> comments;
        std::string err;
        bool ok = false;
        {
            std::lock_guard<std::mutex> lock(g_api_mutex);
            ok = g_api->playlist_comments(target.id, 20, comments, err);
        }
        app_post([ok, comments, err, target, back] {
            g_state.loading = false;
            if(!ok) {
                app_notice("评论失败: " + err);
            } else {
                g_state.comments = comments;
                g_state.active_comment_title = target.name + " 的评论";
                g_state.comment_back_mode = back;
                g_state.selected = 0;
                g_state.mode = ViewMode::Comments;
                g_state.notice.clear();
            }
            app_invalidate();
        });
    });
}

// 扫本地音乐要遍历整个目录树,大曲库上要好几秒,绝不能压在渲染线程上。
static void load_local_music() {
    const uint64_t generation = ++g_local_generation;
    g_state.loading = true;
    app_progress("扫描本地音乐...");
    app_invalidate();
    const std::string root = g_paths.music_dir;
    run_async([root, generation] {
        std::vector<Song> songs = scan_local_music(root);
        app_post([generation, songs] {
            if(generation != g_local_generation) return;  // 有更新的一次扫描顶掉了它
            g_state.loading = false;
            g_state.local_songs = songs;
            g_state.selected = 0;
            g_state.mode = ViewMode::LocalMusic;
            app_notice(songs.empty() ? "本地音乐为空" : "");
            app_invalidate();
        });
    });
}

static void clear_cache() {
    const uint64_t generation = ++g_cache_clear_generation;
    g_state.loading = true;
    app_progress("清理下载缓存...");
    app_invalidate();
    const std::string directory = g_paths.download_dir;
    // 播放缓存也在同一批里清掉:原版边下边播不落盘,这边每首都会存一份,不清
    // 的话它会一直涨,用户还找不到地方删。
    const std::string play_cache = g_paths.play_cache;
    run_async([directory, play_cache, generation] {
        const int removed = clear_download_cache(directory) + clear_download_cache(play_cache);
        app_post([generation, removed] {
            if(generation != g_cache_clear_generation) return;
            g_state.loading = false;
            app_notice("已清理 " + std::to_string(removed) + " 个缓存");
            app_invalidate();
        });
    });
}

// 歌词单独一条代:换歌就作废上一首的请求,免得慢的那首回来把新歌的歌词盖掉。
static void request_lyrics(const Song &song) {
    const uint64_t generation = ++g_lyrics_generation;
    g_state.lyrics.clear();
    g_state.lyric_offset = 0;
    g_lyric_active = -1;
    if(song.local || song.id == 0) return;
    const Song target = song;
    run_async([target, generation] {
        std::vector<LyricLine> lines;
        {
            std::lock_guard<std::mutex> lock(g_api_mutex);
            std::string err;
            g_api->lyrics(target.id, lines, err);
        }
        app_post([generation, lines] {
            if(generation != g_lyrics_generation) return;
            g_state.lyrics = lines;
            g_state.lyric_offset = 0;
            g_lyric_active = -1;
            app_invalidate();
        });
    });
}

// 封面同样单独一条代。换歌第一件事就是把上一首的封面撤掉 —— 否则新歌的封面
// 回来之前,面板上挂着的还是上一张图。首页那台唱片机用的是同一张图,所以这边
// 一进一出也要跟着走一遍。
static void request_cover(const Song &song) {
    const uint64_t generation = ++g_cover_generation;
    cover_clear();
    record_clear_cover();
    if(song.cover_url.empty()) return;  // 没有就一直是占位图,不用起线程
    // 尺寸在主线程算好再带进去:工作线程不该去碰字号这些界面状态。
    const int side = ui_cover_size();
    const std::string url = song.cover_url;
    run_async([url, side, generation] {
        std::vector<uint8_t> pixels;
        if(!cover_fetch(url, side, pixels)) return;
        app_post([generation, side, pixels] {
            if(generation != g_cover_generation) return;
            cover_set(pixels, side);
            record_set_cover(pixels, side);
            app_invalidate();
        });
    });
}

// ── 播放列表 ─────────────────────────────────────────────────────────────────

static bool same_song(const Song &left, const Song &right) {
    if(left.id != 0 || right.id != 0) return left.id != 0 && left.id == right.id;
    return !left.path.empty() && left.path == right.path;
}

static void append_unique_song(std::vector<Song> &songs, const Song &song) {
    for(Song &existing : songs) {
        if(same_song(existing, song)) {
            existing = song;  // 同 ID 但元数据更新了(比如刚拿到时长),就地替换
            return;
        }
    }
    songs.push_back(song);
}

static int index_of_song(const std::vector<Song> &songs, const Song &target) {
    for(size_t i = 0; i < songs.size(); i++)
        if(same_song(songs[i], target)) return (int)i;
    return -1;
}

static void add_song(const Song &song) {
    append_unique_song(g_state.queue, song);
    if(g_state.current < 0) g_state.current = 0;
    save_queue_state();
    app_notice("已加入播放列表");
    app_invalidate();
}

static void add_songs(const std::vector<Song> &songs) {
    for(const Song &song : songs) append_unique_song(g_state.queue, song);
    if(g_state.current < 0 && !g_state.queue.empty()) g_state.current = 0;
    save_queue_state();
    app_notice("已加入 " + std::to_string(songs.size()) + " 首");
    app_invalidate();
}

// ── 播放 ─────────────────────────────────────────────────────────────────────

static void play_song(const Song &song);
static void play_queued_from(int index, int attempts, int start_ms = 0);
static void play_one(const Song &song, bool skip_on_failure, int attempts, int start_ms = 0);
static void start_playback(const Song &song, const std::string &play_path, bool skip_on_failure,
                           int attempts, int start_ms);
static void fm_next_from(int index, int attempts);
static void skip_failed_song(const std::string &err, int attempts);

// FM 这条流有个「请求在后台飞、用户已经换了别的事」的窗口。回来的结果认这个号,
// 对不上就整个丢掉 —— 尤其别让一批迟到的歌把已经离开的 FM 又拽回来接着放。
static uint64_t g_fm_generation = 0;

// 一首放不出来就跳下一首。队列和私人FM 是两条独立的流,跳法不一样,所以在这儿
// 分一次岔 —— play_one 和 player 事件那边只认这一个入口。
static void skip_failed_song(const std::string &err, int attempts) {
    if(g_state.fm_active) {
        if(g_state.fm_songs.empty() || attempts >= 3) {
            g_state.fm_active = false;
            g_state.playing = false;
            g_state.paused = false;
            app_notice("FM 播放失败: 没有可播放歌曲");
            if(!err.empty()) g_state.notice += " (" + err + ")";
            app_invalidate();
            return;
        }
        app_progress("跳过不可播放歌曲...");
        app_invalidate();
        fm_next_from(g_state.fm_index + 1, attempts + 1);
        return;
    }
    if(g_state.queue.empty() || attempts >= (int)g_state.queue.size()) {
        g_state.playing = false;
        g_state.paused = false;
        app_notice("播放失败: 没有可播放歌曲");
        if(!err.empty()) g_state.notice += " (" + err + ")";
        app_invalidate();
        return;
    }
    int next = g_state.current + 1;
    if(next < 0 || next >= (int)g_state.queue.size()) next = 0;
    app_progress("跳过不可播放歌曲...");
    app_invalidate();
    play_queued_from(next, attempts + 1);
}

// 换回队列那条流:FM 到此为止。除了 FM 自己内部的换歌,别处一旦真的开始播
// 一首歌,就说明用户选了别的,流该断了。
static void leave_fm() {
    if(g_state.fm_active) {
        g_fm_generation++;
        g_state.fm_active = false;
        g_state.fm_loading = false;
    }
}

static void play_queued_from(int index, int attempts, int start_ms) {
    leave_fm();
    if(g_state.queue.empty()) {
        g_state.current = -1;
        app_notice("没有歌曲");
        app_invalidate();
        return;
    }
    if(index < 0 || index >= (int)g_state.queue.size()) index = 0;
    g_state.current = index;
    save_queue_state();
    play_one(g_state.queue[index], true, attempts, start_ms);
}

// 音频已经起播之后的收尾。文件播放和流式播放共用 —— 差别只在音频从哪儿来,起播
// 之后界面该显示什么是一样的。start_ms 只用来把进度条定在接回来的那个位置上,
// 真正的跳转在 player 里做。
static void after_play_started(const Song &song, int start_ms) {
    g_state.current_song = song;
    // 解析播放链接这段时间里队列是可能被改的,记住的下标未必还指着这首歌。
    if(g_state.current >= 0 && g_state.current < (int)g_state.queue.size()) {
        g_state.queue[g_state.current] = song;
        save_queue_state();
    }
    g_state.active_gen = player::generation();
    g_state.duration_ms = song.duration_ms;
    g_state.position_ms = start_ms;
    g_state.playing = true;
    g_state.paused = false;
    g_state.buffering = false;
    g_state.notice.clear();
    // 先把「正在播放」画出来,再去做歌词这些慢活,免得音频都响了屏幕还停在
    // 「获取播放链接...」上。
    app_invalidate();
    request_lyrics(song);
    request_cover(song);
}

// 播放路径已经确定(本地文件,或者远程 URL 下到缓存之后的文件)之后走这里。
// 永远在主线程上执行。
static void start_playback(const Song &song, const std::string &play_path, bool skip_on_failure,
                           int attempts, int start_ms) {
    if(play_path.empty()) {
        if(skip_on_failure) {
            skip_failed_song("没有播放路径", attempts);
            return;
        }
        app_notice("播放失败: 没有路径");
        app_invalidate();
        return;
    }
    std::string err;
    if(!player::play(play_path, err, start_ms)) {
        if(skip_on_failure) {
            skip_failed_song(play_failure_text(err), attempts);
            return;
        }
        app_notice("播放失败: " + play_failure_text(err));
        app_invalidate();
        return;
    }
    after_play_started(song, start_ms);
}

// 远程歌:交给播放器边下边解,不等整首下完。缓存命中时 play_stream 内部会转成
// 上面那条本地文件的路。
static void start_stream_playback(const Song &song, const std::string &url, int quality_br,
                                  bool skip_on_failure, int attempts, int start_ms) {
    std::string err;
    if(!player::play_stream(url, song.id, quality_br, err, start_ms)) {
        if(skip_on_failure) {
            skip_failed_song(play_failure_text(err), attempts);
            return;
        }
        app_notice("播放失败: " + play_failure_text(err));
        app_invalidate();
        return;
    }
    after_play_started(song, start_ms);
}

static void play_one(const Song &song, bool skip_on_failure, int attempts, int start_ms) {
    g_state.current_song = song;
    g_state.current = index_of_song(g_state.queue, song);
    if(song.local || !song.path.empty()) {
        start_playback(song, song.path, skip_on_failure, attempts, start_ms);
        return;
    }
    if(!probe_online()) {
        if(skip_on_failure) {
            skip_failed_song(kErrOffline, attempts);
            return;
        }
        app_notice(std::string("播放失败: ") + kErrOffline);
        app_invalidate();
        return;
    }
    // 取链接在后台:断网时这个请求要等到超时才回来,压在渲染线程上就是整屏卡死。
    // 拿到链接就交给播放器边下边播,下载不再占着这里的等待。
    app_progress("获取播放链接...");
    app_invalidate();
    const uint64_t generation = ++g_play_generation;
    const Song target = song;
    const int br = kQualityOptions[g_state.quality_index].br;
    run_async([target, generation, br, skip_on_failure, attempts, start_ms] {
        std::string url;
        int duration_ms = 0;
        std::string err;
        bool ok = false;
        {
            std::lock_guard<std::mutex> lock(g_api_mutex);
            ok = g_api->song_url(target.id, br, url, duration_ms, err);
        }
        app_post([target, generation, br, skip_on_failure, attempts, start_ms, ok, url, duration_ms,
                  err] {
            if(generation != g_play_generation) return;  // 更新的播放请求顶掉了它
            if(!ok) {
                if(skip_on_failure) {
                    skip_failed_song(play_failure_text(err), attempts);
                } else {
                    g_state.playing = false;
                    g_state.paused = false;
                    app_notice("播放失败: " + play_failure_text(err));
                    app_invalidate();
                }
                return;
            }
            Song resolved = target;
            if(duration_ms > 0) resolved.duration_ms = duration_ms;
            start_stream_playback(resolved, url, br, skip_on_failure, attempts, start_ms);
        });
    });
}

static void play_song(const Song &song) {
    leave_fm();
    g_queued_failure_attempts = 0;
    play_one(song, false, 0);
}

static void replace_and_play(const std::vector<Song> &songs, int start = 0) {
    leave_fm();
    g_queued_failure_attempts = 0;
    g_state.queue = songs;
    g_state.current = 0;
    if(songs.empty()) {
        app_notice("没有歌曲");
        app_invalidate();
        return;
    }
    save_queue_state();
    if(start < 0 || start >= (int)songs.size()) start = 0;
    play_queued_from(start, 0);
}

// ── 私人FM ───────────────────────────────────────────────────────────────────

static void fm_fetch_append();

// 跳到第 index 首。越界就说明这批见底了,拉新的一批接上 —— 那时按当时的
// fm_index 往下走,免得「拉到一半用户按了下一首」让这个下标过期。
static void fm_next_from(int index, int attempts) {
    if(!g_state.fm_active) return;
    if(index < 0) index = 0;
    if(index < (int)g_state.fm_songs.size()) {
        g_state.fm_index = index;
        g_state.selected = index;
        play_one(g_state.fm_songs[index], true, attempts);
        return;
    }
    if(g_state.fm_loading) return;  // 已经有一批在路上,等它回来接着走
    app_progress("正在续下一批...");
    app_invalidate();
    fm_fetch_append();
}

static void fm_fetch_append() {
    if(g_state.fm_loading) return;
    g_state.fm_loading = true;
    const uint64_t generation = g_fm_generation;
    run_async([generation] {
        std::vector<Song> more;
        std::string err;
        bool ok = false;
        {
            std::lock_guard<std::mutex> lock(g_api_mutex);
            ok = g_api->personal_fm(more, err);
        }
        app_post([generation, ok, more, err] {
            // 这中间 FM 停了或重开了,这一批就不算数了 —— 尤其别让它把已经离开的
            // FM 又拽回来接着放。
            if(generation != g_fm_generation) return;
            g_state.fm_loading = false;
            g_state.loading = false;
            if(!ok) {
                g_state.fm_active = false;
                app_notice("FM 读取失败: " + err);
                app_invalidate();
                return;
            }
            for(const Song &song : more) append_unique_song(g_state.fm_songs, song);
            if(g_state.fm_index + 1 >= (int)g_state.fm_songs.size()) {
                // 服务端这批全和手上重复,盘不动了 —— 停在这首,别空转请求。
                g_state.fm_active = false;
                app_notice("FM 没有更多可推的歌了");
                app_invalidate();
                return;
            }
            g_state.notice.clear();
            fm_next_from(g_state.fm_index + 1, 0);
        });
    });
}

static void start_personal_fm() {
    if(!require_online()) return;
    if(!g_state.logged_in) {
        load_account();
        if(!g_state.logged_in) return;
    }
    g_fm_generation++;
    g_state.fm_songs.clear();
    g_state.fm_index = -1;
    g_state.fm_active = true;
    g_state.fm_loading = false;
    g_state.mode = ViewMode::PersonalFm;
    g_state.selected = 0;
    g_state.loading = true;
    app_progress("读取私人FM...");
    app_invalidate();
    fm_fetch_append();
}

static void enqueue_download(const Song &song) {
    if(song.local) {
        app_notice("本地歌曲无需下载");
        app_invalidate();
        return;
    }
    if(!require_online()) return;
    bool added = false;
    std::string err;
    downloader::enqueue(song, added, err);
    g_state.downloads = downloader::snapshot();
    if(!err.empty()) app_notice("下载队列保存失败: " + err);
    else if(!added) app_notice("已在下载队列");
    else app_notice("已加入下载队列");
    app_invalidate();
}

static void open_download_queue() {
    g_state.downloads = downloader::snapshot();
    g_state.selected = 0;
    g_state.mode = ViewMode::DownloadQueue;
    g_state.notice.clear();
    downloader::kick();
    app_invalidate();
}

// ── 设置 ─────────────────────────────────────────────────────────────────────

static void persist_settings() {
    StoredSettings settings;
    settings.quality_br = kQualityOptions[g_state.quality_index].br;
    settings.eq = g_state.eq_index;
    settings.font_size = g_state.font_size;
    std::string err;
    if(!save_settings(g_paths.settings, settings, err))
        app_notice("设置保存失败: " + err);
}

static void change_quality(int delta) {
    int index = g_state.quality_index + delta;
    while(index < 0) index += kQualityCount;
    index %= kQualityCount;
    g_state.quality_index = index;
    downloader::set_quality(kQualityOptions[index].br);
    persist_settings();
    app_notice(std::string("音质: ") + kQualityOptions[index].label);
    app_invalidate();
}

static void change_eq(int delta) {
    int index = g_state.eq_index + delta;
    while(index < 0) index += kEqCount;
    index %= kEqCount;
    g_state.eq_index = index;
    player::set_eq_filter(kEqOptions[index].filter);
    persist_settings();
    if(g_state.playing) {
        play_song(g_state.current_song);
        return;
    }
    app_notice(std::string("EQ: ") + kEqOptions[index].label);
    app_invalidate();
}

static void change_font_size(int delta) {
    int size = g_state.font_size + delta * 2;
    if(size < 20) size = 20;
    if(size > 60) size = 60;
    g_state.font_size = size;
    persist_settings();
    app_notice("字号: " + std::to_string(size));
    app_invalidate();
}

// 主题不落 app 自己的 settings.json —— 它是共享键,和启动器 / pjournal / 阅读器
// 读的是 ~/.pjournal-lvgl/settings/theme 那一份,改完全系统一起变。
static void change_theme(int delta) {
    const int count = (int)theme_table().size();
    int index = (theme_index() + delta) % count;
    if(index < 0) index += count;
    theme_set_index(index);
    ui_theme_reload();
    app_notice(std::string("主题: ") + theme_current().label);
    app_invalidate();
}

// ── 音量浮层 ─────────────────────────────────────────────────────────────────

static void adjust_volume(int delta) {
    int volume = g_state.volume + delta;
    if(volume < 0) volume = 0;
    if(volume > 100) volume = 100;
    g_state.volume = volume;
    player::set_volume(volume);
    save_volume(g_paths.volume, volume);
    g_state.volume_until_ms = app_now_ms() + 1000;
    app_invalidate();
}

// ── 按键路由 ─────────────────────────────────────────────────────────────────

static bool handle_global_key(int key) {
    switch(key) {
    case KEY_LSHIFT_TAP:
        // 只在有文本框的视图里当英文开关;别处轻点左 Shift 就是确认(→ action OK)。
        if((g_state.mode == ViewMode::Search || g_state.mode == ViewMode::Login ||
            (g_state.mode == ViewMode::PlaylistSearch &&
             !g_state.playlist_search_list_focus)) &&
           typix_ime().active()) {
            typix_ime().toggle_english();
            return true;
        }
        return false;
    case KEY_PAGE_DOWN:
        adjust_volume(-5);
        return true;
    case KEY_PAGE_UP:
        adjust_volume(5);
        return true;
    case KEY_IME_TOGGLE:
        typix_ime().set_active(!typix_ime().active());
        return true;
    case KEY_FULLWIDTH_TOGGLE:
        typix_ime().toggle_fullwidth();
        return true;
    case KEY_TRAD_TOGGLE:
        typix_ime().toggle_trad();
        return true;
    case KEY_VOLUME_UP:
        adjust_volume(5);
        return true;
    case KEY_VOLUME_DOWN:
        adjust_volume(-5);
        return true;
    case KEY_HELP:
        g_state.mode = ViewMode::Help;
        return true;
    default: return false;
    }
}

static void append_login_text(const std::string &text) {
    if(g_state.login_field == 0) g_state.login_phone += text;
    else g_state.login_captcha += text;
}

static void delete_login_text() {
    if(g_state.login_field == 0) utf8_pop_back(g_state.login_phone);
    else utf8_pop_back(g_state.login_captcha);
}

// 输入法上屏的串往哪儿放:两个搜索视图和登录视图有文本框。
static void append_ime_text(const std::string &text) {
    if(text.empty()) return;
    if(g_state.mode == ViewMode::Search || g_state.mode == ViewMode::PlaylistSearch)
        g_state.query += text;
    else if(g_state.mode == ViewMode::Login) append_login_text(text);
}

static bool selected_song_of(const std::vector<Song> &songs, Song &out) {
    if(g_state.selected < 0 || g_state.selected >= (int)songs.size()) return false;
    out = songs[g_state.selected];
    return true;
}

static bool handle_search_key(Action act, int ch) {
    switch(act) {
    case Action::Back:
        if(typix_ime().composing()) typix_ime().set_active(false);
        else g_state.mode = ViewMode::Home;
        return true;
    case Action::OK:
        if(!g_state.results.empty() && g_state.selected >= 0 &&
           g_state.selected < (int)g_state.results.size())
            play_song(g_state.results[g_state.selected]);
        else
            run_search();
        return true;
    case Action::Play: {
        Song song;
        if(selected_song_of(g_state.results, song)) play_song(song);
        return true;
    }
    case Action::Add: {
        Song song;
        if(selected_song_of(g_state.results, song)) add_song(song);
        return true;
    }
    case Action::Download: {
        Song song;
        if(selected_song_of(g_state.results, song)) enqueue_download(song);
        return true;
    }
    case Action::Clear: {
        Song song;
        if(selected_song_of(g_state.results, song)) show_song_comments(song);
        return true;
    }
    case Action::Up:
        g_state.selected = move_selection(g_state.selected, (int)g_state.results.size(), -1);
        return true;
    case Action::Down:
        g_state.selected = move_selection(g_state.selected, (int)g_state.results.size(), 1);
        return true;
    case Action::Search: run_search(); return true;
    case Action::Rune:
        if(ch == 8 || ch == 127) utf8_pop_back(g_state.query);
        else if(ch >= 32 && ch < 127) g_state.query.push_back((char)ch);
        return true;
    default: return false;
    }
}

static bool playlist_search_has_selection() {
    return g_state.selected >= 0 &&
           g_state.selected < (int)g_state.playlist_search_results.size();
}

static bool handle_playlist_search_key(Action act, int ch) {
    const bool list_focus = g_state.playlist_search_list_focus;
    const int count = (int)g_state.playlist_search_results.size();
    switch(act) {
    case Action::Back:
        // 组字时先把输入法收掉；列表 → 搜索框 → 上一级菜单，一级一级退。
        if(typix_ime().composing()) {
            typix_ime().set_active(false);
        } else if(list_focus) {
            g_state.playlist_search_list_focus = false;
            typix_ime().set_active(true);
        } else {
            g_state.mode = ViewMode::Home;
        }
        return true;
    case Action::OK:
        // 搜索框里 Enter 是搜索；列表里 Enter 是进当前歌单。
        if(list_focus && playlist_search_has_selection())
            fetch_playlist_songs(g_state.playlist_search_results[g_state.selected], true,
                                 ViewMode::PlaylistSearch, nullptr);
        else
            run_playlist_search();
        return true;
    case Action::Add:
        if(!list_focus) return true;
        if(playlist_search_has_selection())
            fetch_playlist_songs(g_state.playlist_search_results[g_state.selected], false,
                                 ViewMode::PlaylistSearch,
                                 [](std::vector<Song> songs) { add_songs(songs); });
        return true;
    case Action::Play:
        if(!list_focus) return true;
        if(playlist_search_has_selection())
            fetch_playlist_songs(g_state.playlist_search_results[g_state.selected], false,
                                 ViewMode::PlaylistSearch,
                                 [](std::vector<Song> songs) { replace_and_play(songs); });
        return true;
    case Action::Clear:
        if(!list_focus) return true;
        if(playlist_search_has_selection())
            show_playlist_comments(g_state.playlist_search_results[g_state.selected]);
        return true;
    case Action::Up:
    case Action::Down: {
        const int delta = act == Action::Up ? -1 : 1;
        if(list_focus) {
            g_state.selected = move_selection(g_state.selected, count, delta);
        } else if(count > 0) {
            // 搜索框里按方向键直接进列表。
            g_state.playlist_search_list_focus = true;
            g_state.selected = clamp_selection(g_state.selected, count);
        }
        return true;
    }
    case Action::Search: run_playlist_search(); return true;
    case Action::Rune:
        if(list_focus) return true;
        if(ch == 8 || ch == 127) utf8_pop_back(g_state.query);
        else if(ch >= 32 && ch < 127) g_state.query.push_back((char)ch);
        return true;
    default: return false;
    }
}

static bool handle_home_key(Action act, int ch) {
    switch(act) {
    case Action::Rune:
        if(ch == 'h' || ch == 'H') {
            g_state.mode = ViewMode::Help;
            return true;
        }
        if(ch == 'm' || ch == 'M') {
            g_state.mode = ViewMode::Menu;
            return true;
        }
        if(ch == 'f' || ch == 'F') {
            g_state.mode = ViewMode::Cover;
            return true;
        }
        if(ch == 'i' || ch == 'I') {
            g_state.info_open = !g_state.info_open;
            return true;
        }
        if(ch == 'l' || ch == 'L') {
            toggle_like();
            return true;
        }
        if(ch == 'r' || ch == 'R') {
            load_similar_songs();
            return true;
        }
        if(ch == '-') {
            adjust_volume(-5);
            return true;
        }
        if(ch == '=' || ch == '+') {
            adjust_volume(5);
            return true;
        }
        return false;
    case Action::Clear:
        if(g_state.current_song.id == 0 && g_state.current_song.path.empty() &&
           !(g_state.current >= 0 && g_state.current < (int)g_state.queue.size())) {
            app_notice("没有正在播放的歌曲");
            return true;
        }
        show_song_comments(g_state.current_song.id != 0 || !g_state.current_song.path.empty()
                              ? g_state.current_song
                              : g_state.queue[g_state.current]);
        return true;
    case Action::Search:
        g_state.mode = ViewMode::Search;
        g_state.notice.clear();
        return true;
    case Action::Help:
        g_state.mode = ViewMode::Help;
        return true;
    case Action::OK:
        if(g_state.playing) {
            std::string err;
            if(player::pause_toggle(err)) g_state.paused = !g_state.paused;
            else app_notice(err);
        } else if(!g_state.queue.empty()) {
            play_song(g_state.queue[clamp_selection(g_state.current, (int)g_state.queue.size())]);
        }
        return true;
    case Action::Left:
        if(g_state.fm_active) {
            fm_next_from(g_state.fm_index - 1, 0);
            return true;
        }
        if(!g_state.queue.empty()) {
            int next = g_state.current - 1;
            if(next < 0) next = (int)g_state.queue.size() - 1;
            play_song(g_state.queue[next]);
        }
        return true;
    case Action::Right:
        if(g_state.fm_active) {
            fm_next_from(g_state.fm_index + 1, 0);
            return true;
        }
        if(!g_state.queue.empty()) {
            const int count = (int)g_state.queue.size();
            const int next = (g_state.current + 1) % count;
            play_song(g_state.queue[next < 0 ? 0 : next]);
        }
        return true;
    case Action::Up:
        g_state.mode = ViewMode::Lyrics;
        return true;
    case Action::Down:
        g_state.mode = ViewMode::Playlist;
        return true;
    case Action::VolumeDown:
        adjust_volume(-5);
        return true;
    case Action::VolumeUp:
        adjust_volume(5);
        return true;
    default: return false;
    }
}

// 全屏封面:只有「退出这一屏」这一个动作。再按 f、Esc(Back)或 OK 都回首页。
// l 例外 —— 看大图时想喜欢一下很正常,没必要先退回首页。
static bool handle_cover_key(Action act, int ch) {
    if(act == Action::Back || act == Action::OK ||
       (act == Action::Rune && (ch == 'f' || ch == 'F'))) {
        g_state.mode = ViewMode::Home;
        return true;
    }
    if(act == Action::Rune && (ch == 'l' || ch == 'L')) {
        toggle_like();
        return true;
    }
    return false;
}

static bool handle_menu_key(Action act) {
    switch(act) {
    case Action::Back: g_state.mode = ViewMode::Home; return true;
    case Action::Up:
        g_state.menu_selected = move_selection(g_state.menu_selected, kMenuCount, -1);
        return true;
    case Action::Down:
        g_state.menu_selected = move_selection(g_state.menu_selected, kMenuCount, 1);
        return true;
    case Action::OK:
        switch(g_state.menu_selected) {
        case 0:
            g_state.mode = ViewMode::Login;
            g_state.notice.clear();
            typix_ime().set_active(false);
            break;
        case 1: load_account(); break;
        case 2: load_playlists(); break;
        case 3: load_daily_songs(); break;
        case 4: load_recommend_playlists(); break;
        case 5:
            g_state.mode = ViewMode::Search;
            g_state.notice.clear();
            break;
        case 6:
            g_state.mode = ViewMode::PlaylistSearch;
            g_state.playlist_search_list_focus = false;
            typix_ime().set_active(true);
            g_state.notice.clear();
            break;
        case 7: load_hot_search(); break;
        case 8:
            g_state.mode = ViewMode::Playlist;
            if(g_state.selected < 0 && !g_state.queue.empty()) g_state.selected = g_state.current;
            break;
        case 9: open_download_queue(); break;
        case 10: load_local_music(); break;
        case 11:
            g_state.mode = ViewMode::Settings;
            g_state.notice.clear();
            break;
        case 12: start_personal_fm(); break;
        case 13: load_heartbeat(); break;
        case 14: load_similar_songs(); break;
        default: break;
        }
        return true;
    default: return false;
    }
}

static bool handle_settings_key(Action act) {
    switch(act) {
    case Action::Back: g_state.mode = ViewMode::Menu; return true;
    case Action::Up:
        g_state.settings_selected = move_selection(g_state.settings_selected, 5, -1);
        return true;
    case Action::Down:
        g_state.settings_selected = move_selection(g_state.settings_selected, 5, 1);
        return true;
    case Action::Left:
        if(g_state.settings_selected == 0) change_quality(-1);
        else if(g_state.settings_selected == 1) change_eq(-1);
        else if(g_state.settings_selected == 2) change_font_size(-1);
        else if(g_state.settings_selected == 4) change_theme(-1);
        else return false;
        return true;
    case Action::Right:
    case Action::OK:
        switch(g_state.settings_selected) {
        case 0: change_quality(1); break;
        case 1: change_eq(1); break;
        case 2: change_font_size(1); break;
        case 3: clear_cache(); break;
        case 4: change_theme(1); break;
        default: break;
        }
        return true;
    case Action::Clear:
        if(g_state.settings_selected != 3) return false;
        clear_cache();
        return true;
    default: return false;
    }
}

static bool handle_login_key(Action act, int ch) {
    switch(act) {
    case Action::Back:
        if(typix_ime().composing()) typix_ime().set_active(false);
        else {
            g_state.mode = ViewMode::Menu;
            g_state.notice.clear();
        }
        return true;
    case Action::Up:
        g_state.login_field = move_selection(g_state.login_field, 2, -1);
        return true;
    case Action::Down:
        g_state.login_field = move_selection(g_state.login_field, 2, 1);
        return true;
    case Action::OK: login_with_captcha(); return true;
    case Action::Rune:
        if(ch == 's' || ch == 'S') send_login_code();
        else if(ch == 8 || ch == 127) delete_login_text();
        else if(ch >= 32 && ch < 127) append_login_text(std::string(1, (char)ch));
        return true;
    default: return false;
    }
}

static bool handle_hot_search_key(Action act) {
    switch(act) {
    case Action::Back: g_state.mode = ViewMode::Menu; return true;
    case Action::Up:
        g_state.selected = move_selection(g_state.selected, (int)g_state.hot_keywords.size(), -1);
        return true;
    case Action::Down:
        g_state.selected = move_selection(g_state.selected, (int)g_state.hot_keywords.size(), 1);
        return true;
    case Action::OK:
        if(g_state.selected >= 0 && g_state.selected < (int)g_state.hot_keywords.size()) {
            g_state.query = g_state.hot_keywords[g_state.selected];
            g_state.mode = ViewMode::Search;
            run_search();
        }
        return true;
    default: return false;
    }
}

static bool handle_playlists_key(Action act, const std::vector<Playlist> &playlists,
                                 ViewMode back_mode) {
    switch(act) {
    case Action::Back: g_state.mode = ViewMode::Menu; return true;
    case Action::Up:
        g_state.selected = move_selection(g_state.selected, (int)playlists.size(), -1);
        return true;
    case Action::Down:
        g_state.selected = move_selection(g_state.selected, (int)playlists.size(), 1);
        return true;
    case Action::OK:
        if(g_state.selected >= 0 && g_state.selected < (int)playlists.size())
            fetch_playlist_songs(playlists[g_state.selected], true, back_mode, nullptr);
        return true;
    case Action::Add:
        if(g_state.selected >= 0 && g_state.selected < (int)playlists.size())
            fetch_playlist_songs(playlists[g_state.selected], false, back_mode,
                                 [](std::vector<Song> songs) { add_songs(songs); });
        return true;
    case Action::Play:
        if(g_state.selected >= 0 && g_state.selected < (int)playlists.size())
            fetch_playlist_songs(playlists[g_state.selected], false, back_mode,
                                 [](std::vector<Song> songs) { replace_and_play(songs); });
        return true;
    case Action::Clear:
        if(g_state.selected >= 0 && g_state.selected < (int)playlists.size())
            show_playlist_comments(playlists[g_state.selected]);
        return true;
    default: return false;
    }
}

static bool handle_song_list_key(Action act, const std::vector<Song> &songs, ViewMode back_mode) {
    switch(act) {
    case Action::Back:
        g_state.mode = back_mode;
        return true;
    case Action::Up:
        g_state.selected = move_selection(g_state.selected, (int)songs.size(), -1);
        return true;
    case Action::Down:
        g_state.selected = move_selection(g_state.selected, (int)songs.size(), 1);
        return true;
    case Action::Add: {
        Song song;
        if(selected_song_of(songs, song)) add_song(song);
        return true;
    }
    case Action::OK: {
        // 只放光标这一首,已有的播放列表不动。
        Song song;
        if(selected_song_of(songs, song)) play_song(song);
        return true;
    }
    case Action::Play: {
        // 整张列表当播放列表,从光标那首开始。
        if(g_state.selected < 0 || g_state.selected >= (int)songs.size()) return true;
        replace_and_play(songs, g_state.selected);
        return true;
    }
    case Action::Download: {
        Song song;
        if(selected_song_of(songs, song)) enqueue_download(song);
        return true;
    }
    case Action::Clear: {
        Song song;
        if(selected_song_of(songs, song)) show_song_comments(song);
        return true;
    }
    default: return false;
    }
}

// 私人FM 这一屏。歌是它自己那条流里的(fm_songs),不是 g_state.queue。OK 从光标
// 那首重新放起,n/→ 直接下一首,s 把正在放的这首捞进播放列表 —— FM 不占队列,想
// 留下来只能这么捞。Back 退回首页,歌继续放着。
static bool handle_personal_fm_key(Action act, int ch) {
    switch(act) {
    case Action::Back: g_state.mode = ViewMode::Home; return true;
    case Action::Up:
        g_state.selected = move_selection(g_state.selected, (int)g_state.fm_songs.size(), -1);
        return true;
    case Action::Down:
        g_state.selected = move_selection(g_state.selected, (int)g_state.fm_songs.size(), 1);
        return true;
    case Action::Rune:
        if(ch == 'n' || ch == 'N') {
            fm_next_from(g_state.fm_index + 1, 0);
            return true;
        }
        if(ch == 's' || ch == 'S') {
            if(g_state.fm_index >= 0 && g_state.fm_index < (int)g_state.fm_songs.size())
                add_song(g_state.fm_songs[g_state.fm_index]);
            return true;
        }
        return false;
    case Action::OK:
    case Action::Play:
        if(g_state.selected >= 0 && g_state.selected < (int)g_state.fm_songs.size())
            fm_next_from(g_state.selected, 0);
        return true;
    case Action::Add: {
        Song song;
        if(selected_song_of(g_state.fm_songs, song)) add_song(song);
        return true;
    }
    case Action::Clear: {
        Song song;
        if(selected_song_of(g_state.fm_songs, song)) show_song_comments(song);
        return true;
    }
    default: return false;
    }
}

static bool handle_download_queue_key(Action act) {
    switch(act) {
    case Action::Back: g_state.mode = ViewMode::Menu; return true;
    case Action::Up:
        g_state.selected = move_selection(g_state.selected, (int)g_state.downloads.size(), -1);
        return true;
    case Action::Down:
        g_state.selected = move_selection(g_state.selected, (int)g_state.downloads.size(), 1);
        return true;
    case Action::OK:
    case Action::Play: {
        if(g_state.selected < 0 || g_state.selected >= (int)g_state.downloads.size()) return true;
        const DownloadTask task = g_state.downloads[g_state.selected];
        if(task.state == DownloadState::Failed) {
            downloader::retry(task.id);
            g_state.downloads = downloader::snapshot();
            app_notice("已重新加入下载");
        } else if(task.state == DownloadState::Done) {
            app_notice("已完成");
        } else {
            app_notice("下载进行中");
        }
        return true;
    }
    case Action::Download:
        if(g_state.selected >= 0 && g_state.selected < (int)g_state.downloads.size()) {
            downloader::remove(g_state.downloads[g_state.selected].id);
            g_state.downloads = downloader::snapshot();
            g_state.selected = clamp_selection(g_state.selected, (int)g_state.downloads.size());
            app_notice("已移除");
        }
        return true;
    case Action::Clear:
        downloader::clear();
        g_state.downloads.clear();
        g_state.selected = -1;
        app_notice("下载队列已清空");
        return true;
    default: return false;
    }
}

static bool handle_lyrics_key(Action act, int ch) {
    switch(act) {
    case Action::Back: g_state.mode = ViewMode::Home; return true;
    case Action::Rune:
        if(ch == 'l' || ch == 'L') {
            toggle_like();
            return true;
        }
        if(ch == 'r' || ch == 'R') {
            load_similar_songs();
            return true;
        }
        return false;
    case Action::Up:
        if(g_state.lyric_offset > 0) g_state.lyric_offset--;
        return true;
    case Action::Down:
        if(g_state.lyric_offset + 1 < (int)g_state.lyrics.size()) g_state.lyric_offset++;
        return true;
    case Action::OK:
        if(g_state.playing) {
            std::string err;
            if(player::pause_toggle(err)) g_state.paused = !g_state.paused;
            else app_notice(err);
        }
        return true;
    default: return false;
    }
}

static bool handle_comments_key(Action act) {
    switch(act) {
    case Action::Back:
        g_state.mode = g_state.comment_back_mode != ViewMode::Home ? g_state.comment_back_mode
                                                                   : ViewMode::Home;
        return true;
    case Action::Up:
        g_state.selected = move_selection(g_state.selected, (int)g_state.comments.size(), -1);
        return true;
    case Action::Down:
        g_state.selected = move_selection(g_state.selected, (int)g_state.comments.size(), 1);
        return true;
    case Action::OK:
        if(g_state.selected < 0 || g_state.selected >= (int)g_state.comments.size()) return false;
        g_state.comment_scroll = 0;
        g_state.mode = ViewMode::CommentDetail;
        return true;
    default: return false;
    }
}

static bool handle_comment_detail_key(Action act) {
    switch(act) {
    case Action::Back:
    case Action::OK: g_state.mode = ViewMode::Comments; return true;
    case Action::Up:
    case Action::Down:
        if(g_state.selected < 0 || g_state.selected >= (int)g_state.comments.size()) return false;
        g_state.comment_scroll += (act == Action::Down ? 1 : -1);
        if(g_state.comment_scroll < 0) g_state.comment_scroll = 0;
        // 上界由渲染层按实际行数夹 —— 这里拿不到折行后的行数。
        return true;
    default: return false;
    }
}

static void remove_queued_song() {
    if(g_state.selected < 0 || g_state.selected >= (int)g_state.queue.size()) return;
    const Song removed = g_state.queue[g_state.selected];
    g_state.queue.erase(g_state.queue.begin() + g_state.selected);
    if(g_state.queue.empty()) {
        g_state.current = -1;
        g_state.selected = -1;
        app_notice("播放列表已清空");
        return;
    }
    if(same_song(removed, g_state.current_song)) g_state.current = -1;
    else if(g_state.current > g_state.selected) g_state.current--;
    if(g_state.selected >= (int)g_state.queue.size())
        g_state.selected = (int)g_state.queue.size() - 1;
    app_notice("已移除");
}

static bool handle_playlist_key(Action act) {
    switch(act) {
    case Action::Back: g_state.mode = ViewMode::Home; return true;
    case Action::Up:
        g_state.selected = move_selection(g_state.selected, (int)g_state.queue.size(), -1);
        return true;
    case Action::Down:
        g_state.selected = move_selection(g_state.selected, (int)g_state.queue.size(), 1);
        return true;
    case Action::OK:
    case Action::Play:
        if(g_state.selected >= 0 && g_state.selected < (int)g_state.queue.size())
            play_song(g_state.queue[g_state.selected]);
        return true;
    case Action::Download:
        remove_queued_song();
        save_queue_state();
        return true;
    case Action::Clear:
        g_state.queue.clear();
        g_state.current = -1;
        g_state.selected = -1;
        app_notice("播放列表已清空");
        save_queue_state();
        return true;
    default: return false;
    }
}

// 按当前视图分发一个动作。返回 false 表示这个键在这个视图里没有意义。
static bool route_view(Action act, int ch) {
    if(act == Action::None) return false;
    // 帮助从哪儿都进得去 —— 除了正在打字的那两个视图,那里的 '?' 是正文。
    if(act == Action::Help && g_state.mode != ViewMode::Search &&
       g_state.mode != ViewMode::PlaylistSearch &&
       g_state.mode != ViewMode::Login) {
        g_state.mode = ViewMode::Help;
        return true;
    }
    switch(g_state.mode) {
    case ViewMode::Search: return handle_search_key(act, ch);
    case ViewMode::PlaylistSearch: return handle_playlist_search_key(act, ch);
    case ViewMode::Menu: return handle_menu_key(act);
    case ViewMode::Settings: return handle_settings_key(act);
    case ViewMode::Login: return handle_login_key(act, ch);
    case ViewMode::HotSearch: return handle_hot_search_key(act);
    case ViewMode::UserPlaylists:
        return handle_playlists_key(act, g_state.playlists, ViewMode::UserPlaylists);
    case ViewMode::RecommendPlaylists:
        return handle_playlists_key(act, g_state.recommend_playlists, ViewMode::RecommendPlaylists);
    case ViewMode::PlaylistSongs:
        return handle_song_list_key(act, g_state.playlist_songs, g_state.playlist_back_mode);
    case ViewMode::DailySongs:
        return handle_song_list_key(act, g_state.daily_songs, ViewMode::Menu);
    case ViewMode::LocalMusic:
        return handle_song_list_key(act, g_state.local_songs, ViewMode::Menu);
    case ViewMode::SimiSong:
        return handle_song_list_key(act, g_state.similar_songs, ViewMode::Menu);
    case ViewMode::Heartbeat:
        return handle_song_list_key(act, g_state.heartbeat_songs, ViewMode::Menu);
    case ViewMode::PersonalFm: return handle_personal_fm_key(act, ch);
    case ViewMode::DownloadQueue: return handle_download_queue_key(act);
    case ViewMode::Lyrics: return handle_lyrics_key(act, ch);
    case ViewMode::Comments: return handle_comments_key(act);
    case ViewMode::CommentDetail: return handle_comment_detail_key(act);
    case ViewMode::Playlist: return handle_playlist_key(act);
    case ViewMode::Help:
        if(act == Action::Back || act == Action::OK || act == Action::Help ||
           (act == Action::Rune && (ch == 'h' || ch == 'H'))) {
            g_state.mode = ViewMode::Home;
            return true;
        }
        return false;
    case ViewMode::Cover: return handle_cover_key(act, ch);
    default: return handle_home_key(act, ch);
    }
}

static void handle_key(int key) {
    if(key == 0) return;
    // 小智语音浮层挂着时,Esc 先收它。
    if(ui_voice_key(key)) return;
    // △ 和 ✕长按:直接退出(回启动器)。启动器那边就是这个约定 —— 补存已经在
    // 各处改状态时随手落了盘,这里不用再问一句「确认吗」。
    if(key == KEY_POWER) {
        g_quit = true;
        return;
    }
    if(handle_global_key(key)) {
        app_invalidate();
        return;
    }
    // 打字视图才把键先交给输入法 —— 和 Go 版在 handleSearchKey /
    // handleLoginKey 里调 ime.HandleKey 的位置一致。要是全局先问一遍,输入法开着
    // 的时候首页的 'q' 也会被它当编码吃掉,退都退不出去。
    // 搜歌单视图列表有焦点时不算打字视图,方向键/Enter 不能被输入法截走。
    if(g_state.mode == ViewMode::Search || g_state.mode == ViewMode::Login ||
       (g_state.mode == ViewMode::PlaylistSearch && !g_state.playlist_search_list_focus)) {
        std::string committed;
        if(typix_ime().handle_key(key, committed)) {
            append_ime_text(committed);
            app_invalidate();
            return;
        }
    }
    KeyAction ka = action_for_key(key);
    // Go 版是在各视图的 default 分支里直接比对 '\b' 的,actionForKey 认不出它。
    if(ka.action == Action::None && (key == 8 || key == 127)) ka = {Action::Rune, key};
    // 首页上的 Back / q 就是退出,不弹确认页。
    if(g_state.mode == ViewMode::Home &&
       (ka.action == Action::Back || (ka.action == Action::Rune && (ka.ch == 'q' || ka.ch == 'Q')))) {
        g_quit = true;
        return;
    }
    if(route_view(ka.action, ka.ch)) app_invalidate();
}

extern "C" void app_handle_key(int key) { handle_key(key); }

void app_key(int key) { handle_key(key); }

void app_tap_row(int index) {
    if(index < 0) return;
    switch(g_state.mode) {
    case ViewMode::Login:
        // 楼上点一下是「切到这一栏」,不该顺手把登录发出去。
        g_state.login_field = clamp_selection(index, 2);
        app_invalidate();
        return;
    case ViewMode::Menu: g_state.menu_selected = index; break;
    case ViewMode::Settings: g_state.settings_selected = index; break;
    case ViewMode::PlaylistSearch:
        // 点歌单行等于把焦点移到列表再 Enter。
        g_state.playlist_search_list_focus = true;
        g_state.selected = index;
        break;
    case ViewMode::Help:
    case ViewMode::Cover:
    case ViewMode::CommentDetail: return;
    default: g_state.selected = index; break;
    }
    if(route_view(Action::OK, 0)) app_invalidate();
}

void app_tap(int x, int y, lv_obj_t *obj) {
    // 点击落在哪儿由 ui.cpp 自己判断 —— 界面每次重绘都整片重建,命中表都跟着那一帧走,
    // 放在这里维护会立刻过期。
    if(ui_handle_tap(x, y, obj)) app_invalidate();
}

void app_swipe(lv_dir_t dir) {
    // 只有首页那张唱盘认上下划 —— 别的视图(歌词、列表)有自己的滚动键,先不动它们。
    if(g_state.mode != ViewMode::Home) return;
    const bool open = dir == LV_DIR_TOP;
    if(g_state.info_open == open) return;
    g_state.info_open = open;
    app_invalidate();
}

// ── 事件循环 ─────────────────────────────────────────────────────────────────

// 输入法连接、preedit、候选都是从 D-Bus 异步回来的,没人按键也会变(连上、掉线、
// fcitx5 自己刷新)。每轮 tick 比一份签名,变了才置脏 —— 否则「输入法未连接」会一直
// 挂在屏幕上,直到你恰好按下一个键。
static std::string ime_signature() {
    TypixIme &ime = typix_ime();
    std::string sig;
    sig += ime.connected() ? 'C' : 'c';
    sig += ime.active() ? 'A' : 'a';
    sig += ime.english() ? 'E' : 'e';
    sig += ime.fullwidth() ? 'F' : 'f';
    sig += ime.trad() ? 'T' : 't';
    sig += ime.composition();
    sig += '\x1f';
    sig += std::to_string(ime.highlight_index());
    sig += ':';
    sig += std::to_string(ime.current_page());
    sig += ':';
    for(const std::string &cand : ime.candidates()) {
        sig += cand;
        sig += '\x1e';
    }
    return sig;
}

// 屏幕上真正会变的那点进度:歌词视图的高亮行,或者首页的整秒读数。解码器每秒报
// 几十次进度,比这两样都快得多,所以只在「看得见的部分」变了才重画。
static int progress_key() {
    switch(g_state.mode) {
    case ViewMode::Lyrics: return active_lyric_index(g_state.lyrics, g_state.position_ms);
    case ViewMode::Home: return g_state.position_ms / 1000;
    default: return 0;
    }
}

static void pump_player_events() {
    PlayerEvent event;
    while(player::poll(event)) {
        if(g_state.active_gen == 0 || event.generation != g_state.active_gen) continue;
        switch(event.kind) {
        case PlayerEvent::Duration:
            g_queued_failure_attempts = 0;
            g_state.duration_ms = event.duration_ms;
            g_dirty = true;
            break;
        case PlayerEvent::Progress:
            g_queued_failure_attempts = 0;
            if(g_state.playing && !g_state.paused) g_state.position_ms = event.position_ms;
            if(progress_key() != g_drawn_progress) g_dirty = true;
            break;
        case PlayerEvent::Completed:
            g_queued_failure_attempts = 0;
            if(g_state.fm_active) {
                fm_next_from(g_state.fm_index + 1, 0);
            } else if(!g_state.queue.empty()) {
                int next = g_state.current + 1;
                if(next >= (int)g_state.queue.size()) next = 0;
                play_queued_from(next, 0);
            }
            g_dirty = true;
            break;
        case PlayerEvent::Failed:
            // 传输层错误(网线松了/连接被重置)显示成「网络无连接」,和取链接那条
            // 失败路一个口径 —— 用户看到的应该是同一句话。
            event.error = play_failure_text(event.error);
            if(g_state.fm_active || (g_state.queue.size() > 1 && g_state.current >= 0)) {
                g_queued_failure_attempts++;
                skip_failed_song(event.error, g_queued_failure_attempts);
            } else {
                g_state.playing = false;
                g_state.paused = false;
                app_notice("播放错误: " + event.error);
            }
            g_dirty = true;
            break;
        }
    }
}

void app_tick() {
    drain_queue();

    const std::string sig = ime_signature();
    if(sig != g_ime_sig) {
        g_ime_sig = sig;
        g_dirty = true;
    }

    if(downloader::poll_event()) {
        g_state.downloads = downloader::snapshot();
        g_dirty = true;
    }

    pump_player_events();

    // 「缓冲中...」要的是此刻的状态,不是一串事件 —— 直接问播放器,变了才重画。
    const bool buffering = player::buffering();
    if(buffering != g_state.buffering) {
        g_state.buffering = buffering;
        g_dirty = true;
    }

    // 唱片机动起来。播放时盘转、唱针落在盘上;暂停时盘停针还在盘上;没在放针抬到
    // 盘外 —— 状态全由这台机器自己演,首页上不再写「播放中/已暂停」那行字。
    // 它只在自己那一块图上原地重画,不走 ui_render 那套整片重建。
    ui_record_tick(g_state.playing, g_state.paused);

    const uint32_t now = app_now_ms();
    if(g_state.volume_until_ms != 0 && now >= g_state.volume_until_ms) {
        g_state.volume_until_ms = 0;
        g_dirty = true;
    }

    // 到点收提示条(它的原话见 state.notice_until_text 那段注释)。
    if(g_state.notice_until_ms != 0 && now >= g_state.notice_until_ms) {
        if(g_state.notice == g_state.notice_until_text) {
            g_state.notice.clear();
            g_dirty = true;
        }
        g_state.notice_until_ms = 0;
    }

    if(now - g_battery_checked_ms >= 10000) {
        g_battery_checked_ms = now;
        int level = 0;
        const bool ok = battery_level(g_paths.battery, level);
        if(ok != g_state.has_battery || level != g_state.battery) {
            g_state.battery = level;
            g_state.has_battery = ok;
            g_dirty = true;
        }
    }

    // 歌词视图:高亮行变了才重画,并让视图跟着高亮走(用户自己翻过就停在原地,
    // 直到高亮行真的换了下一句)。
    if(g_state.mode == ViewMode::Lyrics && g_state.playing && !g_state.paused) {
        const int active = active_lyric_index(g_state.lyrics, g_state.position_ms);
        if(active != g_lyric_active) {
            g_lyric_active = active;
            if(active >= 0) g_state.lyric_offset = active;
            g_dirty = true;
        }
    }

    // 菜单是要用在线功能的地方,定期探一下连通性;探到了就顺手把下载队列唤醒。
    // 限流是因为这个探测要遍历内核接口表,每次按键都来一遍就太浪费了。
    if(g_state.mode == ViewMode::Menu && now - g_online_checked_ms >= 5000) {
        g_online_checked_ms = now;
        const bool before = g_state.online;
        probe_online();
        if(g_state.online != before) g_dirty = true;
    }

    if(g_dirty) {
        g_dirty = false;
        ui_render(g_state);   // 里面顺带把语音浮层 sync 回来
        g_drawn_progress = progress_key();
    } else {
        // 没重画的那几帧也要推浮层:小智那边写状态文件不走 g_dirty。
        ui_voice_tick();
    }
}

bool app_should_quit() { return g_quit; }

// ===========================================================================
// 后台播放
// ===========================================================================
// 开关在启动器的设置页里,落在共享设置 ~/.pjournal-lvgl/settings/music_background。
// 网易云退出时如果开着这个键、而且正在放队列里的歌,就把「哪首、放到哪儿」写进命令行,
// fork 一个 --bg-play 模式的自己(同一个可执行文件),然后本进程照常退出。后台那个
// 进程不碰 LVGL / framebuffer / 输入,只喂 ALSA、按队列往下放、把进度写进
// bg_state.json;再次进入网易云时 UI 先把它 SIGTERM 掉、读回进度,再从这个位置接着放。
//
// 为什么非得另起进程:启动器的监督进程只有在界面子进程退出后才 fork 出下一个界面,
// 界面不走,网格就回不来 —— 退出和继续播必须是两个进程。
//
// 私人 FM 不参与交接:那是另一条流,不在 queue.json 里,退出时按普通退出处理。

static volatile sig_atomic_t g_bg_stop = 0;
static void bg_on_signal(int) { g_bg_stop = 1; }

static bool background_setting_enabled() {
    const std::string path = home_dir() + "/.pjournal-lvgl/settings/music_background";
    FILE *f = fopen(path.c_str(), "rb");
    if(!f) return false;
    char buf[32] = {0};
    const size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    std::string value(buf, n);
    while(!value.empty() &&
          (value.back() == '\n' || value.back() == '\r' || value.back() == ' '))
        value.pop_back();
    return value == "1";
}

// 这个 pid 确实是那个 --bg-play 进程。kill(pid,0) 只能说明「号还在」,重启后同一个
// 号可能已经被别人用了,所以再看一眼 cmdline。
static bool is_bg_player(pid_t pid) {
    if(pid <= 0) return false;
    if(kill(pid, 0) != 0) return false;
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/cmdline", (int)pid);
    FILE *f = fopen(path, "rb");
    if(!f) return false;
    char buf[256] = {0};
    const size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    return std::string(buf, n).find("--bg-play") != std::string::npos;
}

// 把还在跑的后台进程收掉,读回它停在哪儿。返回 false = 没有需要接的。
static bool take_over_background(int &index, int &position_ms) {
    const pid_t pid = (pid_t)atol(read_whole_file(g_paths.bg_pid).c_str());
    if(!is_bg_player(pid)) {
        remove_file_if_exists(g_paths.bg_pid);
        remove_file_if_exists(g_paths.bg_state);
        return false;
    }
    kill(pid, SIGTERM);
    // 正常情况下它在下一次 50ms 轮询就退了;真卡在网络请求上也不等太久,免得起界面
    // 卡在这儿。SIGKILL 之后用上一次写下的进度,顶多退到当前这首的开头。
    for(int i = 0; i < 40 && is_bg_player(pid); i++) usleep(50000);
    if(is_bg_player(pid)) {
        kill(pid, SIGKILL);
        // 等内核把它的 ALSA fd 收掉,不然紧接着本进程 play() 可能打不开声卡。
        usleep(200000);
    }

    const JsonValue root = JsonValue::parse(read_whole_file(g_paths.bg_state));
    bool ok = false;
    if(root.isObject()) {
        index = root["index"].asInt(-1);
        position_ms = root["position_ms"].asInt(0);
        ok = index >= 0 && position_ms >= 0;
    }
    remove_file_if_exists(g_paths.bg_pid);
    remove_file_if_exists(g_paths.bg_state);
    return ok;
}

// 退出时调用:要不要把播放交给后台?index/position 是交接点。
bool app_background_prepare(int &index, int &position_ms) {
    if(!g_quit) return false;   // 信号退出(关机、sv down)不甩出孤儿进程
    if(!background_setting_enabled()) return false;
    if(g_state.fm_active) return false;
    if(!g_state.playing || g_state.paused) return false;
    if(g_state.current < 0 || g_state.current >= (int)g_state.queue.size()) return false;
    index = g_state.current;
    position_ms = g_state.position_ms;
    return true;
}

// 必须在 player::stop() 之后调用 —— 先放开 ALSA,后台进程才打得开它。
void app_background_launch(int index, int position_ms) {
    char exe[PATH_MAX] = {0};
    const ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if(n <= 0) return;
    char idx_buf[16];
    char ms_buf[16];
    snprintf(idx_buf, sizeof idx_buf, "%d", index);
    snprintf(ms_buf, sizeof ms_buf, "%d", position_ms);
    const pid_t pid = fork();
    if(pid < 0) return;
    if(pid == 0) {
        // 脱离 VT7 的会话:别被控制台信号带走,也别往屏上写东西。
        setsid();
        const int nullfd = open("/dev/null", O_RDWR);
        if(nullfd >= 0) {
            dup2(nullfd, STDIN_FILENO);
            dup2(nullfd, STDOUT_FILENO);
            dup2(nullfd, STDERR_FILENO);
            if(nullfd > STDERR_FILENO) close(nullfd);
        }
        char *argv[] = {exe, (char *)"--bg-play", idx_buf, ms_buf, nullptr};
        execv(exe, argv);
        _exit(127);
    }
}

// --bg-play 模式的入口。跑在 main() 里、LVGL 初始化之前,所以这里不能碰任何界面层。
int app_run_background(int index, int start_ms) {
    init_paths();

    signal(SIGTERM, bg_on_signal);
    signal(SIGINT, bg_on_signal);
    signal(SIGHUP, bg_on_signal);
    signal(SIGPIPE, SIG_IGN);

    // pid 文件先写:界面进来时靠它认人。写失败也接着放 —— 大不了下次接不回来。
    {
        char buf[32];
        snprintf(buf, sizeof buf, "%d", (int)getpid());
        safe_write_file(g_paths.bg_pid, buf);
    }

    StoredSettings settings;
    std::string err;
    load_settings(g_paths.settings, settings, err);
    const int br = kQualityOptions[quality_index_for_br(settings.quality_br)].br;
    if(settings.eq >= 0 && settings.eq < kEqCount)
        player::set_eq_filter(kEqOptions[settings.eq].filter);
    player::set_cache_dir(g_paths.play_cache);
    player::set_volume(load_volume(g_paths.volume, 60));

    StoredQueue queue;
    if(!load_queue(g_paths.queue, queue, err) || queue.songs.empty()) {
        remove_file_if_exists(g_paths.bg_pid);
        return 0;
    }
    if(index < 0 || index >= (int)queue.songs.size()) index = queue.current;
    if(index < 0 || index >= (int)queue.songs.size()) index = 0;

    CloudApi api(g_paths.api_base);
    {
        FILE *f = fopen(g_paths.cookie.c_str(), "rb");
        if(f != nullptr) {
            std::string cookie;
            char buf[4096];
            size_t n = 0;
            while((n = fread(buf, 1, sizeof(buf), f)) > 0) cookie.append(buf, n);
            fclose(f);
            while(!cookie.empty() && (cookie.back() == '\n' || cookie.back() == '\r'))
                cookie.pop_back();
            api.set_cookie(cookie);
        }
    }

    int position_ms = start_ms < 0 ? 0 : start_ms;
    int attempts = 0;
    uint64_t active_gen = 0;
    uint32_t last_state_ms = 0;

    const auto write_state = [&] {
        if(index < 0 || index >= (int)queue.songs.size()) return;
        JsonValue root = JsonValue::object();
        root.set("index", JsonValue(index));
        root.set("song_id", JsonValue((double)queue.songs[index].id));
        root.set("position_ms", JsonValue(position_ms));
        JsonValue::saveToFile(g_paths.bg_state, root);
    };

    const auto start_song = [&](int idx, int resume_ms) -> bool {
        index = idx;
        position_ms = resume_ms < 0 ? 0 : resume_ms;
        const Song &song = queue.songs[idx];
        std::string error;
        if(song.local || !song.path.empty()) {
            if(!player::play(song.path, error, position_ms)) return false;
        } else {
            if(!network_available()) return false;
            std::string url;
            int duration_ms = 0;
            if(!api.song_url(song.id, br, url, duration_ms, error)) return false;
            if(!player::play_stream(url, song.id, br, error, position_ms)) return false;
        }
        active_gen = player::generation();
        // queue.json 的 current 跟着后台走:下次进界面直接读到的就是这一首。
        save_queue(g_paths.queue, queue.songs, index, error);
        write_state();
        last_state_ms = app_now_ms();
        return true;
    };

    bool playing = start_song(index, start_ms);
    while(!g_bg_stop) {
        if(playing) {
            PlayerEvent event;
            while(player::poll(event)) {
                if(event.generation != active_gen) continue;
                if(event.kind == PlayerEvent::Progress) {
                    position_ms = event.position_ms;
                } else if(event.kind == PlayerEvent::Completed ||
                          event.kind == PlayerEvent::Failed) {
                    attempts = 0;
                    playing = start_song((index + 1) % (int)queue.songs.size(), 0);
                    break;
                }
            }
        } else {
            // 一首都起不来(断网、直链全被拒):歇一会儿再试下一首,别打成一秒几百次
            // 的请求风暴。走满一圈就重新数。
            if(++attempts >= (int)queue.songs.size()) attempts = 0;
            for(int i = 0; i < 40 && !g_bg_stop; i++) usleep(50000);
            playing = start_song((index + 1) % (int)queue.songs.size(), 0);
        }

        const uint32_t now = app_now_ms();
        // 进度十秒落一次盘,给 SIGKILL 兜底。正常交接(UI 发 SIGTERM)退出前会写
        // 一次精确的;这个只为「被强杀」时不至于退回太久 —— 闪存也经不起每秒写。
        if(now - last_state_ms >= 10000) {
            last_state_ms = now;
            write_state();
        }
        usleep(50000);
    }

    player::stop();
    write_state();
    // 只有 pid 文件里还是自己才删,别把新拉起的那个进程的戳记抹掉。
    if((pid_t)atol(read_whole_file(g_paths.bg_pid).c_str()) == getpid())
        remove_file_if_exists(g_paths.bg_pid);
    return 0;
}

// ── 启动 ─────────────────────────────────────────────────────────────────────

static void apply_settings() {
    StoredSettings settings;
    std::string err;
    if(!load_settings(g_paths.settings, settings, err)) {
        app_notice("设置读取失败: " + err);
        return;
    }
    g_state.quality_index = quality_index_for_br(settings.quality_br);
    g_state.eq_index = settings.eq;
    g_state.font_size = settings.font_size;
}

void app_create() {
    // 主题要在 ui_init 之前读:那一步就按主题铺屏底色、把唱盘定到对应那档材质。
    theme_load();
    ui_init();
    init_paths();

    static CloudApi api(g_paths.api_base);
    g_api = &api;

    apply_settings();
    player::set_eq_filter(kEqOptions[g_state.eq_index].filter);

    // 上次退出交给后台的那一份:先把进程收掉、读回它停在哪儿。等下面 cookie 和
    // 播放器都配好,再从这个位置接着放(见函数末尾)。
    int bg_index = -1;
    int bg_ms = 0;
    const bool resume_bg = take_over_background(bg_index, bg_ms);

    StoredQueue stored;
    std::string err;
    if(!load_queue(g_paths.queue, stored, err)) {
        app_notice("播放列表读取失败: " + err);
    } else if(!stored.songs.empty()) {
        g_state.queue = stored.songs;
        g_state.current = stored.current;
        g_state.selected = stored.current;
        g_state.current_song = stored.songs[stored.current];
        // 恢复出来的这首也得有封面 —— 不然一开机盘心那块是空的,直到用户按播放。
        request_cover(g_state.current_song);
    }

    g_state.volume = load_volume(g_paths.volume, g_state.volume);
    player::set_volume(g_state.volume);

    // cookie 是登录态的载体,原版就放在一个纯文本文件里然后原样带进请求头。
    {
        FILE *f = fopen(g_paths.cookie.c_str(), "rb");
        if(f != nullptr) {
            std::string cookie;
            char buf[4096];
            size_t n = 0;
            while((n = fread(buf, 1, sizeof(buf), f)) > 0) cookie.append(buf, n);
            fclose(f);
            while(!cookie.empty() && (cookie.back() == '\n' || cookie.back() == '\r'))
                cookie.pop_back();
            g_api->set_cookie(cookie);
        }
    }

    downloader::configure(g_paths.download_dir, g_paths.downloads);
    downloader::set_quality(kQualityOptions[g_state.quality_index].br);
    // 取直链这一步要 API 和它的 cookie,队列自己不认识 API —— 注入一个闭包过去。
    // 和界面那些请求共用一把锁:cookie 归 CloudApi 自己改,请求串行化最省事。
    downloader::set_resolver([](const Song &song, int br, std::string &url, std::string &err) {
        int duration_ms = 0;
        std::lock_guard<std::mutex> lock(g_api_mutex);
        return g_api->song_url(song.id, br, url, duration_ms, err);
    });
    player::set_cache_dir(g_paths.play_cache);
    std::string dl_err;
    if(!downloader::restore(dl_err)) app_notice("下载队列读取失败: " + dl_err);
    g_state.downloads = downloader::snapshot();
    downloader::start();

    // 输入法连接丢给 worker 线程建,begin() 自己不等;起不来(没 session bus、
    // fcitx5 没跑)就一直当作「没有输入法」,按键直接走 ASCII 分支,不崩。
    typix_ime().begin();

    g_battery_checked_ms = app_now_ms();
    g_state.battery = 0;
    g_state.has_battery = battery_level(g_paths.battery, g_state.battery);

    g_state.online = network_available();
    if(g_state.online) {
        load_account();
    } else {
        load_local_music();
        if(g_state.notice.empty()) app_notice(kErrOffline);
    }

    // 后台播放接回来:后台已经把 queue.json 的 current 走到这一首了,这里从它报的
    // 毫秒数起播。队列在这期间被改过(index 越界)就放弃,别硬往一首不相干的歌上接。
    if(resume_bg && bg_index >= 0 && bg_index < (int)g_state.queue.size()) {
        g_state.current = bg_index;
        g_state.selected = bg_index;
        g_state.current_song = g_state.queue[bg_index];
        play_queued_from(bg_index, 0, bg_ms);
    }
    app_invalidate();
}
