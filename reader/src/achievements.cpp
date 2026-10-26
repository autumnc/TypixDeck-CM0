#include "achievements.h"

#include "file_util.h"
#include "settings.h"
#include "shelf.h"
#include "util.h"

#include <algorithm>
#include <cstdlib>
#include <ctime>

namespace achievements {

namespace {

constexpr uint64_t kMinute = 60ull * 1000ull;
constexpr uint64_t kHour = 60ull * kMinute;

struct Definition {
    Metric metric;
    uint64_t target;
};

// 档位和上游一致(书签那几档上游的 fork 因为没有书签功能删掉了,我们本来就有
// 书签,留着)。
const std::vector<Definition> &definitions() {
    static const std::vector<Definition> table = {
        {Metric::BooksStarted, 1},
        {Metric::BooksStarted, 5},
        {Metric::BooksStarted, 10},
        {Metric::BooksStarted, 25},
        {Metric::BooksStarted, 50},
        {Metric::Sessions, 1},
        {Metric::Sessions, 10},
        {Metric::Sessions, 25},
        {Metric::Sessions, 50},
        {Metric::Sessions, 100},
        {Metric::Sessions, 200},
        {Metric::BooksFinished, 1},
        {Metric::BooksFinished, 2},
        {Metric::BooksFinished, 3},
        {Metric::BooksFinished, 5},
        {Metric::BooksFinished, 7},
        {Metric::BooksFinished, 10},
        {Metric::BooksFinished, 15},
        {Metric::BooksFinished, 20},
        {Metric::BooksFinished, 25},
        {Metric::BooksFinished, 30},
        {Metric::BooksFinished, 35},
        {Metric::BooksFinished, 40},
        {Metric::BooksFinished, 45},
        {Metric::BooksFinished, 50},
        {Metric::BooksFinished, 55},
        {Metric::BooksFinished, 60},
        {Metric::BooksFinished, 65},
        {Metric::BooksFinished, 70},
        {Metric::BooksFinished, 75},
        {Metric::BooksFinished, 80},
        {Metric::BooksFinished, 85},
        {Metric::BooksFinished, 90},
        {Metric::BooksFinished, 95},
        {Metric::BooksFinished, 100},
        {Metric::TotalMs, 1 * kHour},
        {Metric::TotalMs, 5 * kHour},
        {Metric::TotalMs, 10 * kHour},
        {Metric::TotalMs, 24 * kHour},
        {Metric::TotalMs, 50 * kHour},
        {Metric::TotalMs, 100 * kHour},
        {Metric::TotalMs, 200 * kHour},
        {Metric::GoalDays, 1},
        {Metric::GoalDays, 7},
        {Metric::GoalDays, 30},
        {Metric::GoalDays, 60},
        {Metric::MaxGoalStreak, 3},
        {Metric::MaxGoalStreak, 7},
        {Metric::MaxGoalStreak, 14},
        {Metric::MaxGoalStreak, 30},
        {Metric::MaxGoalStreak, 60},
        {Metric::Bookmarks, 1},
        {Metric::Bookmarks, 10},
        {Metric::Bookmarks, 25},
        {Metric::Bookmarks, 50},
        {Metric::MaxSessionMs, 15 * kMinute},
        {Metric::MaxSessionMs, 30 * kMinute},
        {Metric::MaxSessionMs, 45 * kMinute},
        {Metric::MaxSessionMs, 60 * kMinute},
        {Metric::MaxSessionMs, 90 * kMinute},
        {Metric::MaxSessionMs, 120 * kMinute},
    };
    return table;
}

struct State {
    bool unlocked = false;
    uint32_t unlocked_at = 0;
};

struct Progress {
    uint32_t books_started = 0;
    uint32_t books_finished = 0;
    uint32_t sessions = 0;
    uint64_t total_ms = 0;
    uint32_t goal_days = 0;
    uint32_t max_goal_streak = 0;
    uint32_t bookmarks = 0;
    uint32_t max_session_ms = 0;
};

std::vector<State> g_states;
std::vector<std::string> g_started;
std::vector<std::string> g_finished;
std::vector<size_t> g_pending;
Progress g_progress;
uint32_t g_last_goal_day = 0;
uint32_t g_last_serial = 0;
// reset() 之后当天已经记过的时长得从零算起,不然一 reset 就又解锁一遍。
uint32_t g_reset_day = 0;
uint64_t g_reset_baseline = 0;
bool g_loaded = false;
bool g_dirty = false;

void load_file();

uint64_t goal_ms() { return (uint64_t)g_settings.daily_goal_minutes() * 60000ull; }

bool has(const std::vector<std::string> &v, const std::string &s) {
    return !s.empty() && std::find(v.begin(), v.end(), s) != v.end();
}

uint32_t now_epoch() {
    const time_t t = time(nullptr);
    if(t <= 0 || (uint64_t)t > 0xFFFFFFFFull) return 0;
    return (uint32_t)t;
}

std::string format_span(uint64_t ms) {
    const uint64_t minutes = ms / 60000ull;
    const uint64_t hours = minutes / 60;
    const uint64_t rest = minutes % 60;
    if(hours == 0) return std::to_string(rest) + " 分钟";
    if(rest == 0) return std::to_string(hours) + " 小时";
    return std::to_string(hours) + " 小时 " + std::to_string(rest) + " 分";
}

std::string title_of(const Definition &d) {
    const std::string n = std::to_string(d.target);
    switch(d.metric) {
    case Metric::BooksStarted: return d.target == 1 ? "翻开第一本书" : "翻开 " + n + " 本书";
    case Metric::BooksFinished: return d.target == 1 ? "读完第一本书" : "读完 " + n + " 本书";
    case Metric::Sessions: return d.target == 1 ? "第一次坐下来读书" : n + " 次阅读";
    case Metric::TotalMs: return "累计阅读 " + format_span(d.target);
    case Metric::GoalDays: return d.target == 1 ? "第一个达标日" : n + " 个达标日";
    case Metric::MaxGoalStreak: return "连续 " + n + " 天达标";
    case Metric::Bookmarks: return d.target == 1 ? "第一个书签" : n + " 个书签";
    case Metric::MaxSessionMs: return "一口气读了 " + format_span(d.target);
    }
    return "";
}

std::string desc_of(Metric m) {
    switch(m) {
    case Metric::BooksStarted: return "打开过的每一本都算数";
    case Metric::BooksFinished: return "从头读到尾才算读完";
    case Metric::Sessions: return "坐下来读一次就是一次";
    case Metric::TotalMs: return "时间不会骗人";
    case Metric::GoalDays: return "达成每日阅读目标的日子";
    case Metric::MaxGoalStreak: return "最长连着多少天没断";
    case Metric::Bookmarks: return "舍不得放下的地方记一笔";
    case Metric::MaxSessionMs: return "一次能读多久";
    }
    return "";
}

void ensure() {
    if(g_loaded) return;
    g_loaded = true;
    g_states.assign(definitions().size(), State{});
    load_file();
}

uint64_t value_of(Metric m) {
    switch(m) {
    case Metric::BooksStarted: return g_progress.books_started;
    case Metric::BooksFinished: return g_progress.books_finished;
    case Metric::Sessions: return g_progress.sessions;
    case Metric::TotalMs: return g_progress.total_ms;
    case Metric::GoalDays: return g_progress.goal_days;
    case Metric::MaxGoalStreak: return g_progress.max_goal_streak;
    case Metric::Bookmarks: return g_progress.bookmarks;
    case Metric::MaxSessionMs: return g_progress.max_session_ms;
    }
    return 0;
}

void unlock(size_t index, uint32_t at, bool enqueue) {
    State &s = g_states[index];
    if(s.unlocked) return;
    s.unlocked = true;
    s.unlocked_at = at;
    if(enqueue && g_settings.achievement_popup()) g_pending.push_back(index);
    g_dirty = true;
}

uint32_t reference_time() {
    const uint32_t t = now_epoch();
    return stats::clock_valid(t) ? t : 0;
}

uint32_t effective_today_ms() {
    uint64_t ms = stats::today_ms();
    const uint32_t day = stats::today_ordinal();
    if(day != 0 && day == g_reset_day && ms > g_reset_baseline) ms -= g_reset_baseline;
    else if(day != 0 && day == g_reset_day) ms = 0;
    return ms > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)ms;
}

void evaluate(bool enqueue_popups) {
    const uint32_t at = reference_time();
    for(size_t i = 0; i < definitions().size(); ++i)
        if(value_of(definitions()[i].metric) >= definitions()[i].target) unlock(i, at, enqueue_popups);
}

// ------------------------------------------------ 落盘
//
//   v1
//   state <下标> <已解锁> <解锁时间>
//   started <路径>
//   finished <路径>
//   progress <开始本数> <读完本数> <会话数> <总时长> <达标天> <最长连续> <书签> <最长会话>
//   lastgoal <日序>
//   lastserial <序号>
//   reset <日序> <基线时长>

std::string one_line(const std::string &s) {
    std::string out = s;
    for(char &c : out)
        if(c == '\t' || c == '\n' || c == '\r') c = ' ';
    return out;
}

bool write_file() {
    std::string text = "v1\n";
    for(size_t i = 0; i < g_states.size(); ++i)
        text += "state " + std::to_string(i) + " " + std::to_string(g_states[i].unlocked ? 1 : 0) +
                " " + std::to_string(g_states[i].unlocked_at) + "\n";
    for(const std::string &p : g_started) text += "started " + one_line(p) + "\n";
    for(const std::string &p : g_finished) text += "finished " + one_line(p) + "\n";
    text += "progress " + std::to_string(g_progress.books_started) + " " +
            std::to_string(g_progress.books_finished) + " " + std::to_string(g_progress.sessions) +
            " " + std::to_string(g_progress.total_ms) + " " + std::to_string(g_progress.goal_days) +
            " " + std::to_string(g_progress.max_goal_streak) + " " +
            std::to_string(g_progress.bookmarks) + " " +
            std::to_string(g_progress.max_session_ms) + "\n";
    text += "lastgoal " + std::to_string(g_last_goal_day) + "\n";
    text += "lastserial " + std::to_string(g_last_serial) + "\n";
    text += "reset " + std::to_string(g_reset_day) + " " + std::to_string(g_reset_baseline) + "\n";
    if(!safe_write_file(g_settings.achievements_path(), text)) return false;
    g_dirty = false;
    return true;
}

void load_file() {
    const std::string text = read_whole_file(g_settings.achievements_path());
    size_t start = 0;
    while(start < text.size()) {
        size_t end = text.find('\n', start);
        if(end == std::string::npos) end = text.size();
        std::string line = text.substr(start, end - start);
        start = end + 1;
        while(!line.empty() && line.back() == '\r') line.pop_back();
        if(line.empty()) continue;

        const size_t sp = line.find(' ');
        const std::string key = sp == std::string::npos ? line : line.substr(0, sp);
        const std::string rest = sp == std::string::npos ? std::string() : line.substr(sp + 1);

        if(key == "v1") continue;
        if(key == "state") {
            const size_t sp2 = rest.find(' ');
            const size_t sp3 = sp2 == std::string::npos ? std::string::npos : rest.find(' ', sp2 + 1);
            if(sp2 == std::string::npos || sp3 == std::string::npos) continue;
            const size_t idx = (size_t)strtoul(rest.substr(0, sp2).c_str(), nullptr, 10);
            if(idx >= g_states.size()) continue;
            g_states[idx].unlocked = rest.substr(sp2 + 1, sp3 - sp2 - 1) != "0";
            g_states[idx].unlocked_at = (uint32_t)strtoul(rest.substr(sp3 + 1).c_str(), nullptr, 10);
        } else if(key == "started") {
            if(!rest.empty()) g_started.push_back(rest);
        } else if(key == "finished") {
            if(!rest.empty()) g_finished.push_back(rest);
        } else if(key == "progress") {
            unsigned long long v[8] = {0, 0, 0, 0, 0, 0, 0, 0};
            size_t n = 0;
            size_t pos = 0;
            while(n < 8 && pos <= rest.size()) {
                const size_t next = rest.find(' ', pos);
                const std::string tok =
                    rest.substr(pos, next == std::string::npos ? std::string::npos : next - pos);
                v[n++] = strtoull(tok.c_str(), nullptr, 10);
                if(next == std::string::npos) break;
                pos = next + 1;
            }
            g_progress.books_started = (uint32_t)v[0];
            g_progress.books_finished = (uint32_t)v[1];
            g_progress.sessions = (uint32_t)v[2];
            g_progress.total_ms = v[3];
            g_progress.goal_days = (uint32_t)v[4];
            g_progress.max_goal_streak = (uint32_t)v[5];
            g_progress.bookmarks = (uint32_t)v[6];
            g_progress.max_session_ms = v[7] > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)v[7];
        } else if(key == "lastgoal") {
            g_last_goal_day = (uint32_t)strtoul(rest.c_str(), nullptr, 10);
        } else if(key == "lastserial") {
            g_last_serial = (uint32_t)strtoul(rest.c_str(), nullptr, 10);
        } else if(key == "reset") {
            const size_t sp2 = rest.find(' ');
            if(sp2 == std::string::npos) continue;
            g_reset_day = (uint32_t)strtoul(rest.substr(0, sp2).c_str(), nullptr, 10);
            g_reset_baseline = strtoull(rest.substr(sp2 + 1).c_str(), nullptr, 10);
        }
    }
}

}  // namespace

void reconcile() {
    ensure();

    for(const stats::BookStat &b : stats::books()) {
        if(b.path.empty()) continue;
        if(!has(g_started, b.path)) {
            g_started.push_back(b.path);
            g_dirty = true;
        }
        if(b.completed && !has(g_finished, b.path)) {
            g_finished.push_back(b.path);
            g_dirty = true;
        }
        g_progress.max_session_ms = std::max(g_progress.max_session_ms, b.last_session_ms);
    }
    g_progress.books_started = (uint32_t)g_started.size();
    g_progress.books_finished = (uint32_t)g_finished.size();
    // 累计值只增不减:统计被清过、书被删过都不该把已经拿到的成就收回去。
    g_progress.total_ms = std::max(g_progress.total_ms, stats::total_ms());
    uint32_t sessions = 0;
    for(const stats::BookStat &b : stats::books()) sessions += b.sessions;
    g_progress.sessions = std::max(g_progress.sessions, sessions);
    g_progress.bookmarks = std::max(g_progress.bookmarks, (uint32_t)shelf::count_all_bookmarks());
    g_progress.goal_days = std::max(g_progress.goal_days, stats::goal_days());
    g_progress.max_goal_streak = std::max(g_progress.max_goal_streak, stats::max_streak_days());

    // lastgoal 用来判断「今天是不是第一天达标」,取统计里最晚的达标日。
    for(const stats::DayStat &d : stats::reading_days())
        if(d.ms >= goal_ms()) g_last_goal_day = std::max(g_last_goal_day, d.day);

    evaluate(false);
    if(g_dirty) write_file();
}

void record_session(const stats::SessionSnapshot &snapshot) {
    ensure();
    if(!snapshot.valid || snapshot.serial == 0 || snapshot.serial == g_last_serial ||
       snapshot.path.empty())
        return;

    g_last_serial = snapshot.serial;
    if(!has(g_started, snapshot.path)) {
        g_started.push_back(snapshot.path);
        g_progress.books_started = (uint32_t)g_started.size();
        g_dirty = true;
    }
    g_progress.total_ms += snapshot.session_ms;
    g_progress.max_session_ms = std::max(g_progress.max_session_ms, snapshot.session_ms);
    if(snapshot.counted) g_progress.sessions++;
    if(snapshot.completed_this_session && !has(g_finished, snapshot.path)) {
        g_finished.push_back(snapshot.path);
        g_progress.books_finished = (uint32_t)g_finished.size();
        g_dirty = true;
    }

    // 达标日:今天(可用的)总时长刚跨过目标,并且还没记过今天。
    const uint32_t day = stats::today_ordinal();
    if(day != 0 && g_last_goal_day != day && effective_today_ms() >= goal_ms()) {
        g_progress.goal_days++;
        g_last_goal_day = day;
        // 这一次记进去之后连续天数就是统计那边算出来的那个。
        g_progress.max_goal_streak =
            std::max(g_progress.max_goal_streak, std::max(1u, stats::current_streak_days()));
        g_dirty = true;
    }

    evaluate(true);
    if(g_dirty) write_file();
}

void record_bookmark() {
    ensure();
    g_progress.bookmarks++;
    g_dirty = true;
    evaluate(true);
    write_file();
}

std::vector<View> views() {
    ensure();
    const std::vector<Definition> &defs = definitions();
    std::vector<View> out;
    out.reserve(defs.size());
    for(size_t i = 0; i < defs.size(); ++i) {
        View v;
        v.title = title_of(defs[i]);
        v.desc = desc_of(defs[i].metric);
        v.progress = value_of(defs[i].metric);
        v.target = defs[i].target;
        v.unlocked = g_states[i].unlocked;
        v.unlocked_at = g_states[i].unlocked_at;
        out.push_back(std::move(v));
    }
    // 已解锁的在前面,新解锁的更靠前;没解锁的保持档位顺序(稳定排序)。
    std::stable_sort(out.begin(), out.end(), [](const View &a, const View &b) {
        if(a.unlocked != b.unlocked) return a.unlocked;
        if(a.unlocked && a.unlocked_at != b.unlocked_at) return a.unlocked_at > b.unlocked_at;
        return false;
    });
    return out;
}

int unlocked_count() {
    ensure();
    int n = 0;
    for(const State &s : g_states)
        if(s.unlocked) n++;
    return n;
}

int total_count() { return (int)definitions().size(); }

bool has_pending() {
    ensure();
    return !g_pending.empty();
}

std::string pop_message() {
    ensure();
    if(g_pending.empty()) return "";
    const size_t idx = g_pending.front();
    g_pending.erase(g_pending.begin());
    return "成就解锁:" + title_of(definitions()[idx]);
}

void reset() {
    ensure();
    const uint32_t serial = g_last_serial;
    g_states.assign(definitions().size(), State{});
    g_started.clear();
    g_finished.clear();
    g_pending.clear();
    g_progress = Progress{};
    g_last_goal_day = 0;
    g_last_serial = serial;  // 同一个会话的快照不该再结算一次
    const uint32_t day = stats::today_ordinal();
    g_reset_day = day;
    g_reset_baseline = stats::today_ms();
    g_dirty = true;
    write_file();
}

}  // namespace achievements
