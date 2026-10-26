#include "app.h"

#include "cache.h"
#include "cities.h"
#include "config.h"
#include "qweather.h"

#include <atomic>
#include <chrono>
#include <ctime>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

AppState g_app;

namespace {

// 取数在后台线程跑,界面在主线程读。g_app 里凡是后台会碰的字段(data / cities /
// city_index / load / last_error / search)都过这把锁;界面拿数据一律走 app_view(),
// 在锁里给自己拷一份 —— 直接引用里面的 vector,后台一 resize 就悬空了。
std::mutex g_mu;

std::atomic<bool> g_fetching{false};
std::atomic<unsigned long long> g_rev{0};

// 联网查城市也走后台(GeoAPI 也要几百毫秒),结果回填到 g_app.search。
std::atomic<bool> g_geo_busy{false};

// 下次自动刷新的时刻(monotonic ms)。fetch_worker 写、主线程读,单拎出来做原子量,
// 免得跟 g_mu 纠缠。0 = 还没排过。
std::atomic<unsigned long long> g_next_refresh_ms{0};

constexpr unsigned long long kCityMinRefreshMs = 5 * 60 * 1000;   // 切城市时 5 分钟内不重取

// 缓存超过这个岁数就不再往界面上填 —— 把昨天的天气当今天显示,比多转一会儿圈更糟。
constexpr long long kCacheMaxAgeSec = 6 * 3600;

// 原始响应体,只为落缓存存在。不进 AppView —— 否则每帧都要拷几十 KB。
// 同样过 g_mu。
std::map<std::string, CacheEntry> g_raw_cache;

// 把落盘缓存里还够新的数据填进 data:填上了界面立刻有东西看,没填上的照旧转圈。
// 启动时在发第一次请求之前调一次。
void load_cache_into(std::vector<CityWeather> &data) {
    const std::map<std::string, CacheEntry> cache = cache_load();
    if(cache.empty()) return;

    const long long now = (long long)time(nullptr);
    for(CityWeather &cw : data) {
        const auto it = cache.find(cw.name);
        if(it == cache.end()) continue;
        if(now - it->second.fetchedAt > kCacheMaxAgeSec) continue;
        qw_restore(g_app.cfg, it->second.raw, it->second.fetchedAt, cw);
    }

    std::lock_guard<std::mutex> lk(g_mu);
    g_raw_cache = cache;   // 留着:万一这轮取数失败,下次落盘还能把好数据写回去
}

// 落盘。只写当前城市表里还在的城市,顺手把删掉的城市从缓存文件里剪掉。
// 文件 I/O 放在锁外面 —— 别攥着锁写盘。
void save_cache() {
    std::map<std::string, CacheEntry> snapshot;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for(const City &c : g_app.cities) {
            const auto it = g_raw_cache.find(c.name);
            if(it != g_raw_cache.end()) snapshot[c.name] = it->second;
        }
    }
    if(!snapshot.empty()) cache_save(snapshot);
}

unsigned long long mono_ms() {
    using namespace std::chrono;
    return (unsigned long long)duration_cast<milliseconds>(
               steady_clock::now().time_since_epoch())
        .count();
}

void fetch_worker() {
    // 先把城市表和当前选中项拷一份 —— 取数要跑好几秒,期间用户可能切城市/加城市。
    // 从当前选中的那个开始取:用户正看着的这块先出来。
    std::vector<City> cities;
    int cur = 0;
    WeatherConfig cfg;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        cities = g_app.cities;
        cur = g_app.city_index;
        cfg = g_app.cfg;
    }

    std::vector<int> order;
    if(cur >= 0 && cur < (int)cities.size()) order.push_back(cur);
    for(size_t i = 0; i < cities.size(); ++i)
        if((int)i != cur) order.push_back((int)i);

    std::string last_err;
    for(int idx : order) {
        CityWeather cw;
        cw.name = cities[(size_t)idx].name;
        cw.lat = cities[(size_t)idx].lat;
        cw.lon = cities[(size_t)idx].lon;
        QwRaw raw;
        const bool ok = qw_fetch_all(cfg, cw, &raw);
        if(!ok && cw.error.empty()) cw.error = "取数失败";
        if(!ok) last_err = cw.error;

        // 每取完一个城市就提交 + 落盘,不等整轮跑完 —— 用户正看着的那块是第一个取的,
        // 而他很可能没等其余城市取完就退出了(△ 键直接 execv 回启动器,这个线程当场
        // 蒸发)。落盘趁早,否则「下次进来快一点」就白做了。
        {
            std::lock_guard<std::mutex> lk(g_mu);
            if(idx >= (int)g_app.data.size()) g_app.data.resize(g_app.cities.size());
            if(idx < (int)g_app.data.size()) {
                // 失败时也提交:界面显示上次的缓存 + 错误条。但别把上一次成功的数据
                // 覆盖没了 —— 只在失败且还没有旧数据时才拿这份空壳顶上。
                const bool have_old = g_app.data[(size_t)idx].fetched;
                if(!ok && have_old) g_app.data[(size_t)idx].error = cw.error;
                else g_app.data[(size_t)idx] = cw;
                if(ok) g_raw_cache[cw.name] = CacheEntry{cw.fetchedAt, raw};
                g_rev.fetch_add(1);
            }
        }
        if(ok) save_cache();   // 文件 I/O 在锁外面
    }

    {
        std::lock_guard<std::mutex> lk(g_mu);
        const bool have_cur = g_app.city_index >= 0 &&
                              g_app.city_index < (int)g_app.data.size();
        const bool cur_ok = have_cur && g_app.data[(size_t)g_app.city_index].fetched;
        g_app.load = (g_app.data.empty() || cur_ok) ? LoadState::Done : LoadState::Failed;
        if(cur_ok) g_app.last_error.clear();
        else g_app.last_error = last_err;
    }
    // 下一次自动刷新的时刻从「这轮结束」开始算,不是从开始算。
    g_next_refresh_ms.store(mono_ms() +
                            (unsigned long long)g_app.cfg.refresh_minutes * 60000ULL);
    g_fetching.store(false);
    g_rev.fetch_add(1);
}

void geo_worker(std::string query) {
    WeatherConfig cfg;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        cfg = g_app.cfg;
    }
    std::vector<City> found;
    std::string err;
    const bool ok = qw_geo_lookup(cfg, query, found, &err);

    std::lock_guard<std::mutex> lk(g_mu);
    if(ok) {
        g_app.search.results = found;
        g_app.search.sel = 0;
        g_app.search.msg = "联网找到 " + std::to_string(found.size()) + " 个结果";
    } else {
        g_app.search.msg = "联网搜索失败:" + err;
    }
    g_geo_busy.store(false);
    g_rev.fetch_add(1);
}

}  // namespace

unsigned long long app_now_ms() { return mono_ms(); }

unsigned long long app_revision() { return g_rev.load(); }

AppView app_view() {
    std::lock_guard<std::mutex> lk(g_mu);
    AppView v;
    v.cities = g_app.cities;
    v.city_index = g_app.city_index;
    v.load = g_app.load;
    v.last_error = g_app.last_error;
    if(g_app.city_index >= 0 && g_app.city_index < (int)g_app.data.size()) {
        v.cur = g_app.data[(size_t)g_app.city_index];
        v.has_cur = true;
    }
    v.search = g_app.search;
    v.search.busy = g_geo_busy.load();
    return v;
}

void app_start() {
    g_app.cfg = WeatherConfig{};
    config_load(g_app.cfg);
    config_write_template();
    g_app.cities = cities_load();
    g_app.city_index = 0;
    g_app.data.assign(g_app.cities.size(), CityWeather{});
    for(size_t i = 0; i < g_app.cities.size(); ++i) {
        g_app.data[i].name = g_app.cities[i].name;
        g_app.data[i].lat = g_app.cities[i].lat;
        g_app.data[i].lon = g_app.cities[i].lon;
    }

    // 先拿上次落盘的数据把界面填上 —— 立刻就出画面,不用等这轮取数回来。
    // 太旧的(超过 kCacheMaxAgeSec)不填,宁可多转一会儿圈。
    load_cache_into(g_app.data);

    g_app.load = LoadState::Loading;

    std::string why;
    if(!g_app.cfg.ready(&why)) {
        g_app.load = LoadState::Failed;
        g_app.last_error = why;
        return;   // 配置不全就别发请求了,界面会把 why 显示出来
    }
    app_refresh(true);
}

void app_refresh(bool force) {
    if(g_fetching.load()) return;

    std::string why;
    if(!g_app.cfg.ready(&why)) {
        std::lock_guard<std::mutex> lk(g_mu);
        g_app.load = LoadState::Failed;
        g_app.last_error = why;
        g_rev.fetch_add(1);
        return;
    }
    if(!force) {
        const unsigned long long next = g_next_refresh_ms.load();
        if(next != 0 && mono_ms() < next) return;
        if(g_app.cfg.refresh_minutes == 0) return;   // 设成 0 = 不自动刷新
    }

    g_fetching.store(true);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_app.load = LoadState::Loading;
        g_app.last_error.clear();
    }
    g_rev.fetch_add(1);
    std::thread(fetch_worker).detach();
}

void app_tick() {
    // 到点自动刷新。fetch_worker 会把 g_next_refresh_ms 推到下一轮。
    if(g_app.cfg.refresh_minutes <= 0) return;
    if(g_fetching.load()) return;
    const unsigned long long next = g_next_refresh_ms.load();
    if(next == 0 || mono_ms() < next) return;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if(g_app.load == LoadState::Failed) return;   // 认证/配置不对就别反复撞墙
    }
    app_refresh(false);
}

void app_switch_city(int delta) {
    if(delta == 0) return;
    bool need_fetch = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        const int n = (int)g_app.cities.size();
        if(n <= 0) return;
        g_app.city_index = ((g_app.city_index + delta) % n + n) % n;
        // 切回来先显示缓存;没有缓存或缓存太旧就取一次。
        const bool stale = g_app.city_index >= (int)g_app.data.size() ||
                           !g_app.data[(size_t)g_app.city_index].fetched;
        const unsigned long long next = g_next_refresh_ms.load();
        const bool expired = next == 0 || mono_ms() + kCityMinRefreshMs > next;
        need_fetch = stale || expired;
    }
    g_rev.fetch_add(1);
    if(need_fetch) app_refresh(true);
}

bool app_add_city(const City &c) {
    if(c.name.empty()) return false;
    std::vector<City> snapshot;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for(const City &x : g_app.cities)
            if(x.name == c.name) return false;   // 已经在列表里
        g_app.cities.push_back(c);
        CityWeather cw;
        cw.name = c.name;
        cw.lat = c.lat;
        cw.lon = c.lon;
        g_app.data.push_back(cw);
        g_app.city_index = (int)g_app.cities.size() - 1;   // 加完就切过去
        snapshot = g_app.cities;
    }
    cities_save(snapshot);
    g_rev.fetch_add(1);
    app_refresh(true);
    return true;
}

bool app_remove_city(const std::string &name) {
    std::vector<City> snapshot;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if(g_app.cities.size() <= 1) return false;   // 至少留一个
        int at = -1;
        for(size_t i = 0; i < g_app.cities.size(); ++i)
            if(g_app.cities[i].name == name) {
                at = (int)i;
                break;
            }
        if(at < 0) return false;
        g_app.cities.erase(g_app.cities.begin() + at);
        if(at < (int)g_app.data.size()) g_app.data.erase(g_app.data.begin() + at);
        if(g_app.city_index > at) g_app.city_index -= 1;
        if(g_app.city_index >= (int)g_app.cities.size())
            g_app.city_index = (int)g_app.cities.size() - 1;
        snapshot = g_app.cities;
    }
    cities_save(snapshot);
    g_rev.fetch_add(1);
    return true;
}

// ---- 城市搜索浮层 ----------------------------------------------------------

void app_search_open() {
    std::lock_guard<std::mutex> lk(g_mu);
    g_app.search.open = true;
    g_app.search.query.clear();
    g_app.search.msg.clear();
    g_app.search.sel = 0;
    g_app.search.results = builtin_match("", 12);
    g_rev.fetch_add(1);
}

void app_search_close() {
    std::lock_guard<std::mutex> lk(g_mu);
    g_app.search.open = false;
    g_app.search.query.clear();
    g_app.search.results.clear();
    g_app.search.msg.clear();
    g_rev.fetch_add(1);
}

void app_search_input(int ch) {
    if(ch < 0x20 || ch > 0x7E) return;   // 只收可见 ASCII(城市名走拼音)
    std::lock_guard<std::mutex> lk(g_mu);
    if(!g_app.search.open) return;
    if(g_app.search.query.size() >= 24) return;
    g_app.search.query.push_back((char)ch);
    g_app.search.results = builtin_match(g_app.search.query, 12);
    g_app.search.sel = 0;
    g_app.search.msg.clear();
    g_rev.fetch_add(1);
}

void app_search_backspace() {
    std::lock_guard<std::mutex> lk(g_mu);
    if(!g_app.search.open || g_app.search.query.empty()) return;
    g_app.search.query.pop_back();
    g_app.search.results = builtin_match(g_app.search.query, 12);
    g_app.search.sel = 0;
    g_app.search.msg.clear();
    g_rev.fetch_add(1);
}

void app_search_move(int delta) {
    std::lock_guard<std::mutex> lk(g_mu);
    // 末尾可能多一行「联网搜索」(见 ui.cpp),选中范围要把它算进去。
    int n = (int)g_app.search.results.size();
    if(!g_app.search.query.empty()) n += 1;
    if(n <= 0) return;
    g_app.search.sel = ((g_app.search.sel + delta) % n + n) % n;
    g_rev.fetch_add(1);
}

void app_search_run_geo() {
    if(g_geo_busy.load()) return;
    std::string query;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if(!g_app.search.open || g_app.search.query.empty()) return;
        query = g_app.search.query;
        g_app.search.msg = "正在联网搜索「" + query + "」…";
    }
    g_geo_busy.store(true);
    g_rev.fetch_add(1);
    std::thread(geo_worker, query).detach();
}

void app_search_select(int row) {
    std::lock_guard<std::mutex> lk(g_mu);
    int n = (int)g_app.search.results.size();
    if(!g_app.search.query.empty()) n += 1;   // 末尾那行「联网搜索」
    if(row < 0 || row >= n) return;
    g_app.search.sel = row;
    g_rev.fetch_add(1);
}

void app_search_commit() {
    bool geo_row = false;
    bool have = false;
    bool already = false;
    City pick;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        geo_row = !g_app.search.query.empty() &&
                  g_app.search.sel == (int)g_app.search.results.size();
        if(!geo_row && g_app.search.sel >= 0 &&
           g_app.search.sel < (int)g_app.search.results.size()) {
            pick = g_app.search.results[(size_t)g_app.search.sel];
            have = true;
            for(const City &x : g_app.cities)
                if(x.name == pick.name) {
                    already = true;
                    break;
                }
        }
    }
    if(geo_row) {
        app_search_run_geo();
        return;
    }
    if(!have) return;

    // 已经加过的再选一次就是删掉 —— 省得为「删城市」再找一个键位,列表里那一行
    // 本身就能当开关。
    if(already) {
        const bool ok = app_remove_city(pick.name);
        std::lock_guard<std::mutex> lk(g_mu);
        g_app.search.msg = ok ? "已删掉「" + pick.name + "」" : "至少要留一个城市";
        g_rev.fetch_add(1);
        return;
    }
    if(app_add_city(pick)) {
        app_search_close();
        return;
    }
    std::lock_guard<std::mutex> lk(g_mu);
    g_app.search.msg = pick.name + " 已经在列表里了";
    g_rev.fetch_add(1);
}
