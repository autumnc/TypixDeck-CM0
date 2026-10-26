// 应用状态与业务逻辑:列表 / 详情 / 收藏 / 历史 / 账号 / 播放。
//
// 线程模型:后台线程只做网络 I/O(一次只跑一个任务),结果装进 future;app_tick()
// 在主线程里取出来 apply。所以下面这一堆全局状态都只在主线程读写,不需要锁 ——
// 唯一跨线程的是那个 future 和 http 的取消开关。
//
// 页面结构(卡片列表、详情、二维码)变一次就把 epoch 自增一格,ui.cpp 看到 epoch 变了
// 就整片重建;播放位置、暂停、控件显隐这些每帧都动的东西只自增 revision。
#include "app.h"

#include "http.h"
#include "key_codes.h"
#include "linux_volume.h"
#include "safe_file.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <future>
#include <stdexcept>

// 一页 4×2 = 8 张。分类挪到顶部横排后整宽都归网格,4 列比 3 列用得满,标题也能给到两行。
extern const int kPerPage = 8;
extern const int kCols = 4;
extern const int kRows = 2;

namespace {

using bili::Json;

struct JobResult {
    bool ok = false;
    Json data;
    std::string error;
};

uint32_t now_ms() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint32_t(ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL);
}

// ---- 状态 -------------------------------------------------------------------

Page g_page = Page::Home, g_prev = Page::Home;
bili::Api g_api;
bili::VideoPlayer g_player;

Json g_store = {{"saved", Json::array()}, {"history", Json::array()}};
std::vector<Card> g_cards;
Detail g_detail;
std::string g_status = "连接 B 站…", g_query, g_account = "游客", g_qr_key, g_qr_url;
int g_api_page = 1, g_offset = 0, g_selected = 0, g_part = 0, g_cur_index = 0;
bool g_more = false, g_busy = false, g_cancelled = false, g_logged_in = false;
bool g_playing = false, g_fill = true, g_controls = true, g_muted = false;
Load g_load = Load::Idle;
std::future<JobResult> g_job;
std::function<void(Json)> g_done;

int g_remembered_volume = 50, g_volume = -1;
unsigned long long g_rev = 1, g_epoch = 1;
uint32_t g_qr_next = 0, g_qr_expires = 0, g_controls_at = 0, g_volume_at = 0;
std::string g_video_notice;
uint32_t g_notice_at = 0;

void bump() { g_rev++; }
// 结构变了:ui.cpp 会整片重建。卡片、详情、二维码、播放开始/结束都走这里。
void bump_struct() {
    g_epoch++;
    g_rev++;
}

void set_status(const std::string &text) {
    g_status = text;
    g_notice_at = now_ms();
    g_rev++;
}

std::string path(const char *name) { return bili::data_dir() + "/" + name; }

// ---- 数据结构转换 -----------------------------------------------------------

bool card_from(const Json &v, Card &c) {
    try {
        const auto row = bili::summary(v);
        c.bvid = row.at("bvid").get<std::string>();
        c.title = row.value("title", "未命名视频");
        c.author = row.value("author", "");
        c.duration = row.value("duration", 0);
        c.pic = row.value("pic", "");
        c.poster = v.value("poster", "");
        return true;
    } catch(...) {
        return false;
    }
}

Detail detail_from(const Json &j) {
    Detail d;
    d.bvid = j.value("bvid", "");
    d.title = j.value("title", "未命名视频");
    d.author = j.value("author", "");
    d.desc = j.value("desc", "");
    d.pic = j.value("pic", "");
    d.poster = j.value("poster", "");
    if(j.contains("pages") && j["pages"].is_array())
        for(const auto &p : j["pages"]) {
            const long long cid = p.value("cid", 0LL);
            if(cid > 0) d.parts.push_back({cid, p.value("part", "正片"), p.value("duration", 0)});
            if(d.parts.size() == 256) break;
        }
    d.valid = !d.bvid.empty() && !d.parts.empty();
    return d;
}

// 把详情压成一个能塞进 library.json / summary() 的形状。
Json detail_row() {
    return {{"bvid", g_detail.bvid},
            {"title", g_detail.title},
            {"owner", {{"name", g_detail.author}}},
            {"pic", g_detail.pic},
            {"duration", 0}};
}

// ---- 落盘 -------------------------------------------------------------------

void save_store() {
    std::error_code ec;
    std::filesystem::create_directories(bili::data_dir(), ec);
    try {
        safe_write_file(path("library.json"), g_store.dump(2));
    } catch(...) {}
}

void remember(const char *kind, const Json &v) {
    Json row;
    try {
        row = bili::summary(v);
    } catch(...) {
        return;
    }
    auto &list = g_store[kind];
    for(auto it = list.begin(); it != list.end();) {
        if(it->value("bvid", "") == row["bvid"]) it = list.erase(it);
        else ++it;
    }
    list.insert(list.begin(), row);
    while(list.size() > 100) list.erase(list.end() - 1);
    save_store();
}

bool is_saved() {
    if(!g_detail.valid) return false;
    for(const auto &v : g_store["saved"])
        if(v.value("bvid", "") == g_detail.bvid) return true;
    return false;
}

// ---- 后台任务 ---------------------------------------------------------------
// 同一时刻只跑一个。msg 会立刻显示在状态行上。
void work(const std::string &msg, std::function<Json()> run, std::function<void(Json)> done) {
    if(g_busy) return;
    http_cancel_set(false);
    g_busy = true;
    g_cancelled = false;
    g_status = msg;
    g_notice_at = now_ms();
    g_done = std::move(done);
    g_job = std::async(std::launch::async, [run] {
        JobResult r;
        try {
            r.data = run();
            r.ok = true;
        } catch(const std::exception &e) {
            r.error = e.what();
        }
        return r;
    });
    bump();
}

// ---- 取数 -------------------------------------------------------------------

Json fetch_list(Page p, const std::string &q, int n) {
    if(p == Page::Search) return g_api.search(q, n);
    return g_api.popular(n);
}

Json fetch_detail(const std::string &id) {
    auto d = g_api.detail(id);
    try {
        d["poster"] = g_api.poster(d);
    } catch(...) {}
    return d;
}

void covers();   // 前向声明:load_list 收完列表后接着拉封面

void load_list() {
    if(g_page == Page::Saved || g_page == Page::History) {
        g_cards.clear();
        for(const auto &v : g_store[g_page == Page::Saved ? "saved" : "history"]) {
            Card c;
            if(card_from(v, c)) g_cards.push_back(c);
        }
        g_more = false;
        g_offset = g_selected = 0;
        g_load = Load::Done;
        bump_struct();
        covers();
        return;
    }
    const Page source = g_page;
    const std::string q = g_query;
    const int n = g_api_page;
    g_load = Load::Loading;
    work("正在加载视频…", [source, q, n] { return fetch_list(source, q, n); }, [](Json j) {
        g_cards.clear();
        if(j.contains("items"))
            for(const auto &v : j["items"]) {
                Card c;
                if(card_from(v, c)) g_cards.push_back(c);
            }
        g_more = j.value("more", false);
        g_offset = g_selected = 0;
        g_load = Load::Done;
        bump_struct();
        set_status(g_cards.empty() ? "没有找到视频" : "加载封面…");
        covers();
    });
}

// 只给当前这一屏的卡片拉封面,一次一张、顺序来。
void covers() {
    if(g_busy || g_cards.empty()) return;
    const int start = g_offset;
    Json visible = Json::array();
    for(int i = start; i < std::min<int>(start + kPerPage, (int)g_cards.size()); i++)
        if(g_cards[i].poster.empty())
            visible.push_back({{"bvid", g_cards[i].bvid}, {"pic", g_cards[i].pic}});
    if(visible.empty()) return;
    work("加载封面…", [visible] {
        Json out = Json::array();
        for(auto v : visible) {
            v["poster"] = g_api.poster(v);
            out.push_back(v);
        }
        return out;
    }, [start](Json out) {
        for(size_t i = 0; i < out.size(); i++) {
            const int at = start + (int)i;
            if(at >= (int)g_cards.size()) break;
            g_cards[(size_t)at].poster = out[i].value("poster", "");
        }
        bump_struct();
        set_status(g_cards.empty() ? "没有找到视频" : "W/S 分类 · A/D 翻页 · J/K 选择 · Enter 打开");
    });
}

// ---- 导航 -------------------------------------------------------------------

void stop_video_impl();

void navigate(Page p) {
    if(g_busy) return;
    if(g_playing) stop_video_impl();
    g_qr_url.clear();
    g_qr_key.clear();
    g_page = g_prev = p;
    g_cards.clear();
    g_offset = g_selected = 0;
    g_api_page = 1;
    g_load = Load::Loading;
    bump_struct();
    if(p == Page::Account) {
        set_status("检查登录状态…");
        work("检查登录状态…", [] { return g_api.account(); }, [](Json j) {
            g_logged_in = j.value("logged_in", false);
            g_account = g_logged_in ? j.value("name", "已登录") : "游客";
            set_status("使用手机哔哩哔哩扫码登录");
            bump_struct();
        });
    } else if(p == Page::Search) {
        set_status("实体键输入 · Enter 搜索");
    } else {
        set_status("正在加载视频…");
        load_list();
    }
}

void present_detail(Json j, int index, Page source) {
    g_detail = detail_from(j);
    g_part = 0;
    g_cur_index = index;
    g_offset = index / kPerPage * kPerPage;
    g_selected = index % kPerPage;
    g_prev = source;
    g_page = Page::Detail;
    set_status("Enter 播放 · P 上个 / O 下个 · W/S 分 P");
    bump_struct();
}

void open_detail(int index, bool autoplay) {
    if(g_busy || index < 0 || index >= (int)g_cards.size()) return;
    const std::string id = g_cards[(size_t)index].bvid;
    const Page source = g_page;
    if(g_playing) stop_video_impl();
    work(autoplay ? "正在切换视频…" : "加载视频详情…", [id] { return fetch_detail(id); },
         [index, source, autoplay](Json j) {
             present_detail(std::move(j), index, source);
             if(autoplay) app_start_video();
         });
}

void adjacent(int delta) {
    if(g_busy || g_page != Page::Detail || delta == 0) return;
    const int index = g_cur_index + delta;
    const bool within = index >= 0 && index < (int)g_cards.size();
    const bool remote = g_prev == Page::Home || g_prev == Page::Search;
    const bool can_page = remote && (delta > 0 ? g_more : g_api_page > 1);
    if(within) {
        open_detail(index, g_playing);
        return;
    }
    if(!can_page) {
        set_status(delta > 0 ? "已是列表最后一个视频" : "已是列表第一个视频");
        return;
    }
    const Page source = g_prev;
    const std::string q = g_query;
    const int next_page = g_api_page + delta;
    const bool autoplay = g_playing;
    if(g_playing) stop_video_impl();
    work("正在加载相邻列表…", [source, q, next_page, delta] {
        auto j = fetch_list(source, q, next_page);
        auto &list = j["items"];
        if(!list.empty()) {
            const int idx = delta > 0 ? 0 : (int)list.size() - 1;
            j["detail"] = fetch_detail(list[(size_t)idx].value("bvid", std::string()));
            j["index"] = idx;
        }
        return j;
    }, [next_page, autoplay](Json j) {
        if(!j.contains("items") || j["items"].empty()) {
            set_status("相邻页没有匹配视频 · 返回列表后继续翻页");
            return;
        }
        g_cards.clear();
        for(const auto &v : j["items"]) {
            Card c;
            if(card_from(v, c)) g_cards.push_back(c);
        }
        g_more = j.value("more", false);
        g_api_page = next_page;
        const int idx = j.value("index", 0);
        g_detail = detail_from(j.at("detail"));
        g_part = 0;
        g_cur_index = idx;
        g_offset = idx / kPerPage * kPerPage;
        g_selected = idx % kPerPage;
        g_page = Page::Detail;
        set_status("Enter 播放 · P 上个 / O 下个");
        bump_struct();
        if(autoplay) app_start_video();
    });
}

// ---- 播放 -------------------------------------------------------------------

void stop_video_impl() {
    g_player.stop();
    g_playing = false;
    g_controls = true;
    bump_struct();
    set_status(g_player.error.empty() ? "已停止 · Enter 重新播放" : g_player.error);
}

// 播放中每帧算一遍状态行:缓冲 / 直连 + 音量,或者刚弹出来的那句提示。
void sync_video_status() {
    const uint32_t now = now_ms();
    if(!g_video_notice.empty() && now - g_notice_at < 2500) g_status = g_video_notice;
    else {
        std::string s = g_player.loaded ? "360p 直连" : "正在连接 / 缓冲…";
        if(g_muted) s += "   ·   静音";
        else if(g_volume >= 0) s += "   ·   音量 " + std::to_string(g_volume);
        g_status = s;
    }
    g_rev++;
}

void qr_tick() {
    if(g_busy || g_qr_key.empty() || g_page != Page::Account) return;
    const uint32_t now = now_ms();
    if(now < g_qr_next) return;
    if(now > g_qr_expires) {
        g_qr_key.clear();
        bump_struct();
        set_status("二维码已过期,按 R 刷新");
        return;
    }
    const std::string key = g_qr_key;
    g_qr_next = now + 3000;
    work("等待扫码确认…", [key] { return g_api.poll(key); }, [](Json j) {
        const int code = j.value("code", -1);
        if(code == 0) {
            g_qr_key.clear();
            g_qr_url.clear();
            navigate(Page::Account);
        } else if(code == 86038) {
            g_qr_key.clear();
            bump_struct();
            set_status("二维码已过期,按 R 刷新");
        } else if(code == 86090) {
            set_status("已扫码,请在手机上确认");
        } else if(code == 86101) {
            set_status("等待扫码 · R 刷新");
        } else {
            set_status("登录状态异常:" + std::to_string(code));
        }
    });
}

}  // namespace

// ---- 对外接口 ---------------------------------------------------------------

unsigned long long app_revision() { return g_rev; }
unsigned long long app_epoch() { return g_epoch; }

const bili::VideoPlayer &app_player() { return g_player; }

void app_set_viewport(int w, int h) { g_player.set_viewport(w, h); }

AppView app_view() {
    AppView v;
    v.page = g_page;
    v.load = g_load;
    v.busy = g_busy;
    v.status = g_status;
    v.cards = g_cards;
    v.offset = g_offset;
    v.selected = g_selected;
    v.api_page = g_api_page;
    v.more = g_more;
    v.query = g_query;
    v.detail = g_detail;
    v.saved = is_saved();
    v.part = g_part;
    v.account_name = g_account;
    v.logged_in = g_logged_in;
    v.qr_url = g_qr_url;
    v.playing = g_playing;
    v.paused = g_player.paused;
    v.loaded = g_player.loaded;
    v.position = g_player.position;
    v.duration = g_player.duration;
    v.source_w = g_player.source_w();
    v.source_h = g_player.source_h();
    v.video_error = g_player.error;
    v.fill = g_fill;
    v.controls = g_controls;
    v.volume = g_volume;
    v.muted = g_muted;
    return v;
}

void app_start() {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(bili::data_dir()) / "posters", ec);
    try {
        const std::string body = read_whole_file(path("library.json"));
        if(!body.empty()) {
            auto j = Json::parse(body);
            for(const char *k : {"saved", "history"})
                if(j.contains(k) && j[k].is_array()) {
                    Json list = Json::array();
                    for(auto &v : j[k]) {
                        Json row;
                        try {
                            row = bili::summary(v);
                        } catch(...) {
                            continue;
                        }
                        list.push_back(row);
                        if(list.size() == 100) break;
                    }
                    g_store[k] = std::move(list);
                }
        }
    } catch(...) {}
    g_volume = volume_percent_get();
    g_muted = g_volume == 0;
    if(g_volume > 0) g_remembered_volume = g_volume;
    navigate(Page::Home);
}

void app_tick() {
    if(g_playing) {
        g_player.poll();
        if(g_player.ended) {
            g_player.ended = false;
            const std::string err = g_player.error;
            stop_video_impl();
            if(!err.empty()) set_status(err);
        } else {
            sync_video_status();
            if(g_controls && g_player.loaded && !g_player.paused &&
               now_ms() - g_controls_at > 4500) {
                g_controls = false;
                bump();
            }
        }
    }

    if(g_busy && g_job.valid() &&
       g_job.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready) {
        JobResult r = g_job.get();
        g_busy = false;
        auto done = std::move(g_done);
        g_done = nullptr;
        if(g_cancelled) {
            http_cancel_set(false);
            g_cancelled = false;
            set_status("已取消");
        } else if(r.ok) {
            try {
                done(r.data);
            } catch(const std::exception &e) {
                set_status(std::string("响应处理失败 · ") + e.what());
            }
        } else {
            set_status(r.error.empty() ? "网络请求失败" : r.error);
        }
        bump();
    }

    qr_tick();

    const uint32_t now = now_ms();
    if(now - g_volume_at > 1000) {
        g_volume_at = now;
        const int v = volume_percent_get();
        if(v != g_volume) {
            g_volume = v;
            if(v > 0) {
                g_muted = false;
                g_remembered_volume = v;
            }
            bump();
        }
    }
}

void app_navigate(Page p) { navigate(p); }

void app_open_detail(int index, bool autoplay) { open_detail(index, autoplay); }

void app_adjacent(int delta) { adjacent(delta); }

void app_part_step(int delta) {
    if(g_busy || !g_detail.valid || delta == 0) return;
    const int n = (int)g_detail.parts.size();
    g_part = std::clamp(g_part + delta, 0, n - 1);
    bump_struct();
}

void app_start_video() {
    if(g_busy || g_playing || !g_detail.valid) return;
    if(g_part < 0 || g_part >= (int)g_detail.parts.size()) return;
    const std::string id = g_detail.bvid;
    const long long cid = g_detail.parts[(size_t)g_part].cid;
    work("正在解析 360p 播放源…", [id, cid] {
        const auto s = g_api.stream(id, cid);
        return Json{{"url", s.url}, {"duration", s.duration}, {"quality", s.quality}};
    }, [](Json j) {
        remember("history", detail_row());
        try {
            g_player.start({j.at("url").get<std::string>(), j.value("duration", 0),
                            j.value("quality", 16)});
        } catch(const std::exception &e) {
            set_status(e.what());
            return;
        }
        g_playing = true;
        g_fill = true;
        g_controls = true;
        g_controls_at = now_ms();
        g_video_notice.clear();
        bump_struct();
    });
}

void app_stop_video() {
    if(!g_playing) return;
    stop_video_impl();
}

void app_toggle_pause() {
    if(!g_playing) return;
    g_player.pause();
    g_controls_at = now_ms();
    bump();
}

void app_seek(double seconds) {
    if(!g_playing) return;
    g_player.seek(seconds);
    g_controls_at = now_ms();
    bump();
}

void app_seek_relative(double delta) {
    if(!g_playing) return;
    g_player.seek(g_player.position + delta);
    g_controls_at = now_ms();
    bump();
}

void app_toggle_fill() {
    g_fill = !g_fill;
    bump_struct();
}

void app_toggle_controls() {
    g_controls = !g_controls;
    g_controls_at = now_ms();
    bump();
}

void app_toggle_mute() {
    if(g_muted) {
        volume_percent_set(g_remembered_volume);
        g_volume = volume_percent_get();
        g_muted = false;
    } else {
        if(g_volume > 0) g_remembered_volume = g_volume;
        volume_percent_set(0);
        g_volume = volume_percent_get();
        g_muted = true;
    }
    g_video_notice = g_muted ? "已静音" : "已恢复音量";
    g_notice_at = now_ms();
    bump();
}

void app_toggle_saved() {
    if(g_busy || !g_detail.valid) return;
    if(is_saved()) {
        auto &list = g_store["saved"];
        for(auto it = list.begin(); it != list.end();) {
            if(it->value("bvid", "") == g_detail.bvid) it = list.erase(it);
            else ++it;
        }
        save_store();
        set_status("已从本机收藏删除");
    } else {
        remember("saved", detail_row());
        set_status("已加入本机收藏");
    }
    bump_struct();
}

void app_make_qr() {
    if(g_busy || g_page != Page::Account || g_logged_in) return;
    work("正在生成登录二维码…", [] { return g_api.qr(); }, [](Json j) {
        g_qr_key = j.value("key", "");
        g_qr_url = j.value("url", "");
        g_qr_next = now_ms() + 3000;
        g_qr_expires = now_ms() + 170000;
        set_status("请用手机哔哩哔哩扫码");
        bump_struct();
    });
}

void app_logout() {
    if(g_busy) return;
    g_api.logout();
    g_logged_in = false;
    g_account = "游客";
    g_qr_url.clear();
    g_qr_key.clear();
    set_status("已删除本机登录凭据");
    bump_struct();
}

void app_reload() {
    if(g_busy || g_playing) return;
    if(g_page == Page::Account) {
        app_make_qr();
        return;
    }
    if(g_page == Page::Detail) {
        open_detail(g_cur_index, false);
        return;
    }
    load_list();
}

void app_select(int index) {
    if(g_busy) return;
    const int count = std::min<int>(kPerPage, (int)g_cards.size() - g_offset);
    if(index < 0 || index >= count || index == g_selected) return;
    g_selected = index;
    bump_struct();
}

void app_move_selection(int delta) {
    if(g_busy || delta == 0) return;
    const int count = std::min<int>(kPerPage, (int)g_cards.size() - g_offset);
    if(count <= 0) return;
    g_selected = ((g_selected + delta) % count + count) % count;
    bump_struct();
}

void app_page_step(int dir) {
    if(g_busy || dir == 0) return;
    if(!(g_page == Page::Home || g_page == Page::Search)) return;
    if(dir > 0) {
        if(g_offset + kPerPage < (int)g_cards.size()) g_offset += kPerPage;
        else if(g_more) {
            g_api_page++;
            g_offset = g_selected = 0;
            load_list();
            return;
        } else {
            return;
        }
    } else {
        if(g_offset >= kPerPage) g_offset -= kPerPage;
        else if(g_api_page > 1) {
            g_api_page--;
            g_offset = g_selected = 0;
            load_list();
            return;
        } else {
            return;
        }
    }
    g_selected = 0;
    bump_struct();
    covers();
}

void app_delete_current() {
    if(g_busy) return;
    if(!(g_page == Page::Saved || g_page == Page::History)) return;
    const int at = g_offset + g_selected;
    if(at < 0 || at >= (int)g_cards.size()) return;
    auto &list = g_store[g_page == Page::Saved ? "saved" : "history"];
    if(at < (int)list.size()) list.erase(list.begin() + at);
    save_store();
    g_cards.erase(g_cards.begin() + at);
    if(g_offset >= (int)g_cards.size()) g_offset = std::max(0, g_offset - kPerPage);
    if(g_selected >= (int)g_cards.size() - g_offset) g_selected = 0;
    set_status("已从本机列表删除");
    bump_struct();
}

bool app_search_submit(const std::string &query) {
    if(g_busy || query.empty()) return false;
    g_query = query;
    g_api_page = 1;
    g_offset = g_selected = 0;
    g_page = Page::Search;
    load_list();
    return true;
}

void app_set_status(const std::string &text) { set_status(text); }

bool app_key(int key) {
    if(g_playing) {
        int k = key;
        if(k >= 'A' && k <= 'Z') k += 'a' - 'A';
        g_controls_at = now_ms();
        if(k == 27) { app_stop_video(); return true; }
        if(k == 'p') { adjacent(-1); return true; }
        if(k == 'o') { adjacent(1); return true; }
        if(k == '\n' || k == '\r' || k == ' ') { app_toggle_pause(); return true; }
        if(k == 'a' || k == KEY_LEFT) { app_seek_relative(-10); return true; }
        if(k == 'd' || k == KEY_RIGHT) { app_seek_relative(10); return true; }
        if(k == 'q') { app_seek_relative(-60); return true; }
        if(k == 'e') { app_seek_relative(60); return true; }
        if(k == 'f') { app_toggle_fill(); return true; }
        if(k == 'h') { app_toggle_controls(); return true; }
        if(k == 'v') { app_toggle_mute(); return true; }
        return true;   // 播放中别的键一律吞掉,别漏到底下的列表逻辑
    }
    if(g_busy) {
        if(key == 27) {
            g_cancelled = true;
            http_cancel_set(true);
            set_status("正在取消…");
        }
        return true;
    }
    if(key == 27) {
        if(g_page == Page::Detail) {
            g_page = g_prev;
            set_status("W/S 分类 · J/K 选择 · Enter 打开");
            bump_struct();
        } else if(g_page != Page::Home) {
            navigate(Page::Home);
        }
        return true;
    }
    if(g_page == Page::Detail) {
        if(key == 'p' || key == 'P') { adjacent(-1); return true; }
        if(key == 'o' || key == 'O') { adjacent(1); return true; }
        if(key == 'w' || key == 'W' || key == KEY_UP) { app_part_step(-1); return true; }
        if(key == 's' || key == 'S' || key == KEY_DOWN) { app_part_step(1); return true; }
        if(key == '\n' || key == '\r') { app_start_video(); return true; }
        if(key == 'f' || key == 'F') { app_toggle_saved(); return true; }
        return true;
    }
    if(key == 'w' || key == 'W' || key == 's' || key == 'S' ||
       key == KEY_UP || key == KEY_DOWN) {
        const bool back = (key == 'w' || key == 'W' || key == KEY_UP);
        navigate(Page((int(g_page) + 5 + (back ? -1 : 1)) % 5));
        return true;
    }
    if(g_page == Page::Account) {
        if(key == 'r' || key == 'R' || key == '\n' || key == '\r') app_make_qr();
        return true;
    }
    if(key == 'j' || key == 'J' || key == 'k' || key == 'K') {
        app_move_selection((key == 'j' || key == 'J') ? 1 : -1);
        return true;
    }
    if(key == '\n' || key == '\r') {
        open_detail(g_offset + g_selected, false);
        return true;
    }
    if(key == 'r' || key == 'R') {
        app_reload();
        return true;
    }
    if(key == 'a' || key == 'A' || key == 'd' || key == 'D' ||
       key == KEY_LEFT || key == KEY_RIGHT) {
        if(key == KEY_LEFT || key == KEY_RIGHT) app_page_step(key == KEY_RIGHT ? 1 : -1);
        else app_page_step((key == 'd' || key == 'D') ? 1 : -1);
        return true;
    }
    if(key == 8 || key == 127) {
        app_delete_current();
        return true;
    }
    return false;
}
