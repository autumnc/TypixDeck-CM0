#include "stats_store.h"

#include "file_util.h"
#include "settings.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>

namespace stats {

namespace {

// 和上游同一组常数。心跳决定「一页看很久」能记多少,缺口上限挡住「屏幕开着人
// 走了」被记成读书,最短会话决定多短的一次不算一次阅读。
constexpr uint32_t kMaxGapMs = 30u * 60u * 1000u;
constexpr uint32_t kHeartbeatMs = 60u * 1000u;
constexpr uint32_t kCheckpointMs = 10u * 60u * 1000u;
constexpr uint32_t kCheckpointRetryMs = 30u * 1000u;
constexpr uint64_t kMinSessionMs = 3ull * 60ull * 1000ull;
constexpr size_t kMaxSessionLog = 256;

std::vector<BookStat> g_books;
std::vector<DayStat> g_days;  // 全部书按天合并,按 day 升序
std::vector<DayStat> g_session_log;
bool g_loaded = false;
bool g_dirty = false;
uint32_t g_dirty_since = 0;
uint32_t g_save_attempt_at = 0;
// 最后一次「时钟确实对上过」的时间。时钟被改回去(没网、没 RTC)时拿它兜底,
// 免得已经记下的时长按一个新算出来的怪日期落账。
uint32_t g_last_known_at = 0;

struct Active {
    bool on = false;
    size_t book = 0;
    uint32_t last_ms = 0;
    uint64_t accumulated = 0;
    uint8_t start_pct = 0;
    bool start_completed = false;
};
Active g_active;
SessionSnapshot g_last_snapshot;
uint32_t g_serial = 0;

struct Summary {
    bool valid = false;
    uint32_t ref_day = 0;
    uint32_t finished = 0;
    uint64_t goal_ms = 0;
    uint64_t total = 0;
    uint64_t today = 0;
    uint64_t recent7 = 0;
    uint64_t recent30 = 0;
    uint32_t goal_days = 0;
    uint32_t cur_streak = 0;
    uint32_t max_streak = 0;
};
Summary g_summary;

uint32_t now_ms() {
    return (uint32_t)std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

uint32_t now_epoch() {
    const time_t t = time(nullptr);
    if(t <= 0 || (uint64_t)t > 0xFFFFFFFFull) return 0;
    return (uint32_t)t;
}

uint8_t clamp_pct(int pct) {
    if(pct < 0) return 0;
    if(pct > 100) return 100;
    return (uint8_t)pct;
}

uint64_t goal_ms() { return (uint64_t)g_settings.daily_goal_minutes() * 60000ull; }

void invalidate() { g_summary.valid = false; }

void mark_dirty() {
    if(!g_dirty) g_dirty_since = now_ms();
    g_dirty = true;
    invalidate();
}

// ------------------------------------------------------------ 按天的有序序列

void normalize_days(std::vector<DayStat> &days) {
    std::sort(days.begin(), days.end(),
              [](const DayStat &a, const DayStat &b) { return a.day < b.day; });
    std::vector<DayStat> merged;
    merged.reserve(days.size());
    for(const DayStat &d : days) {
        if(!merged.empty() && merged.back().day == d.day) merged.back().ms += d.ms;
        else merged.push_back(d);
    }
    days.swap(merged);
}

void add_ms(std::vector<DayStat> &days, uint32_t day, uint64_t ms) {
    if(day == 0 || ms == 0) return;
    auto it = std::lower_bound(days.begin(), days.end(), day,
                               [](const DayStat &d, uint32_t v) { return d.day < v; });
    if(it == days.end() || it->day != day) days.insert(it, DayStat{day, ms});
    else it->ms += ms;
}

void rebuild_days() {
    g_days.clear();
    for(const BookStat &b : g_books)
        for(const DayStat &d : b.days) add_ms(g_days, d.day, d.ms);
}

// ------------------------------------------------------------ 书籍索引

size_t find_index(const std::string &path) {
    for(size_t i = 0; i < g_books.size(); ++i)
        if(g_books[i].path == path) return i;
    return g_books.size();
}

// 新书插到最前面 —— 列表按「最近在读」排,和界面上的顺序一致。
size_t get_or_create(const std::string &path, const std::string &title,
                     const std::string &author) {
    size_t idx = find_index(path);
    if(idx < g_books.size()) {
        if(!title.empty()) g_books[idx].title = title;
        if(!author.empty()) g_books[idx].author = author;
        return idx;
    }
    BookStat b;
    b.path = path;
    b.title = title;
    b.author = author;
    g_books.insert(g_books.begin(), std::move(b));
    return 0;
}

void touch_book(size_t idx) {
    if(idx == 0 || idx >= g_books.size()) return;
    BookStat b = g_books[idx];
    g_books.erase(g_books.begin() + (std::ptrdiff_t)idx);
    g_books.insert(g_books.begin(), std::move(b));
    if(g_active.on) {
        if(g_active.book == idx) g_active.book = 0;
        else if(g_active.book < idx) g_active.book++;
    }
}

uint32_t latest_known() {
    uint32_t latest = g_last_known_at;
    for(const BookStat &b : g_books) {
        if(clock_valid(b.last_read_at)) latest = std::max(latest, b.last_read_at);
        if(clock_valid(b.first_read_at)) latest = std::max(latest, b.first_read_at);
        if(clock_valid(b.completed_at)) latest = std::max(latest, b.completed_at);
    }
    return latest;
}

// 报一个「信得过的时间」:先看现在,再看上次可信的时间,最后看书里最晚的时间。
uint32_t reference_time(uint32_t preferred, uint32_t book_ts) {
    if(clock_valid(preferred)) return preferred;
    if(clock_valid(g_last_known_at)) return g_last_known_at;
    const uint32_t latest = latest_known();
    if(clock_valid(latest)) return latest;
    return clock_valid(book_ts) ? book_ts : 0;
}

void update_read_time(BookStat &b, uint32_t preferred) {
    const uint32_t t = reference_time(preferred, b.last_read_at);
    if(!clock_valid(t)) return;
    if(b.first_read_at == 0) b.first_read_at = t;
    b.last_read_at = t;
    if(t > g_last_known_at) g_last_known_at = t;
}

void record_day(BookStat &b, uint32_t epoch, uint64_t ms) {
    if(!clock_valid(epoch) || ms == 0) return;
    const uint32_t d = day_ordinal(epoch);
    add_ms(b.days, d, ms);
    add_ms(g_days, d, ms);
}

void append_session_log(uint32_t day, uint32_t ms) {
    if(day == 0 || ms == 0) return;
    g_session_log.push_back(DayStat{day, ms});
    if(g_session_log.size() > kMaxSessionLog)
        g_session_log.erase(g_session_log.begin(),
                            g_session_log.begin() +
                                (std::ptrdiff_t)(g_session_log.size() - kMaxSessionLog));
}

// ------------------------------------------------------------ 落盘
//
// 一行一条。字段用 TAB 分,标题里的 TAB/换行换成空格(shelf.cpp 那份也是这么办
// 的 —— 一行被切歪只丢一条记录,不会带坏整个文件)。
//
//   v1
//   lastclock <epoch>
//   session <日序> <毫秒>
//   book <总时长> <次数> <上次时长> <首次> <最近> <读完于> <进度> <章进度> <读完> <路径> <标题> <作者>
//   bday <日序> <毫秒>            ← 属于上面最近一条 book

std::string one_line(const std::string &s) {
    std::string out = s;
    for(char &c : out)
        if(c == '\t' || c == '\n' || c == '\r') c = ' ';
    return out;
}

std::vector<std::string> split_tabs(const std::string &line) {
    std::vector<std::string> out;
    size_t start = 0;
    for(;;) {
        const size_t tab = line.find('\t', start);
        if(tab == std::string::npos) {
            out.push_back(line.substr(start));
            break;
        }
        out.push_back(line.substr(start, tab - start));
        start = tab + 1;
    }
    return out;
}

uint64_t to_u64(const std::string &s) { return strtoull(s.c_str(), nullptr, 10); }

bool write_file() {
    std::string text = "v1\n";
    text += "lastclock " + std::to_string(g_last_known_at) + "\n";
    for(const DayStat &d : g_session_log)
        text += "session " + std::to_string(d.day) + " " + std::to_string(d.ms) + "\n";
    for(const BookStat &b : g_books) {
        text += "book " + std::to_string(b.total_ms) + " " + std::to_string(b.sessions) + " " +
                std::to_string(b.last_session_ms) + " " + std::to_string(b.first_read_at) + " " +
                std::to_string(b.last_read_at) + " " + std::to_string(b.completed_at) + " " +
                std::to_string((int)b.last_pct) + " " + std::to_string((int)b.chapter_pct) + " " +
                std::to_string(b.completed ? 1 : 0) + "\t" + one_line(b.path) + "\t" +
                one_line(b.title) + "\t" + one_line(b.author) + "\n";
        for(const DayStat &d : b.days)
            text += "bday " + std::to_string(d.day) + " " + std::to_string(d.ms) + "\n";
    }
    g_save_attempt_at = now_ms();
    if(!safe_write_file(g_settings.stats_path(), text)) return false;
    g_dirty = false;
    g_dirty_since = 0;
    return true;
}

void read_file() {
    g_books.clear();
    g_days.clear();
    g_session_log.clear();
    g_last_known_at = 0;

    const std::string text = read_whole_file(g_settings.stats_path());
    BookStat *current = nullptr;
    size_t start = 0;
    while(start < text.size()) {
        size_t end = text.find('\n', start);
        if(end == std::string::npos) end = text.size();
        std::string line = text.substr(start, end - start);
        start = end + 1;
        while(!line.empty() && line.back() == '\r') line.pop_back();
        if(line.empty()) continue;

        // 数值字段用空格分,字符串字段用 TAB 分。书那一条两种混着,所以先按
        // TAB 切成「数值段 | 路径 | 标题 | 作者」,再把数值段按空格拆。
        const size_t tab = line.find('\t');
        const std::string head = tab == std::string::npos ? line : line.substr(0, tab);
        const std::string tail = tab == std::string::npos ? std::string() : line.substr(tab + 1);

        std::vector<std::string> f;
        size_t hs = 0;
        for(;;) {
            const size_t sp = head.find(' ', hs);
            if(sp == std::string::npos) {
                f.push_back(head.substr(hs));
                break;
            }
            f.push_back(head.substr(hs, sp - hs));
            hs = sp + 1;
        }
        if(f.empty()) continue;

        if(f[0] == "v1") continue;
        if(f[0] == "lastclock" && f.size() >= 2) {
            g_last_known_at = (uint32_t)to_u64(f[1]);
        } else if(f[0] == "session" && f.size() >= 3) {
            g_session_log.push_back(DayStat{(uint32_t)to_u64(f[1]), to_u64(f[2])});
        } else if(f[0] == "bday" && f.size() >= 3) {
            if(current != nullptr)
                current->days.push_back(DayStat{(uint32_t)to_u64(f[1]), to_u64(f[2])});
        } else if(f[0] == "book" && f.size() >= 10) {
            // TAB 切在最后一个数值和路径之间:head 是「book + 9 个数」,tail 是
            // 「路径 / 标题 / 作者」三段。
            std::vector<std::string> s = split_tabs(tail);
            BookStat b;
            b.total_ms = to_u64(f[1]);
            b.sessions = (uint32_t)to_u64(f[2]);
            b.last_session_ms = (uint32_t)to_u64(f[3]);
            b.first_read_at = (uint32_t)to_u64(f[4]);
            b.last_read_at = (uint32_t)to_u64(f[5]);
            b.completed_at = (uint32_t)to_u64(f[6]);
            b.last_pct = clamp_pct((int)to_u64(f[7]));
            b.chapter_pct = clamp_pct((int)to_u64(f[8]));
            b.completed = to_u64(f[9]) != 0;
            if(s.size() >= 1) b.path = s[0];
            if(s.size() >= 2) b.title = s[1];
            if(s.size() >= 3) b.author = s[2];
            if(b.path.empty()) {
                current = nullptr;
                continue;
            }
            g_books.push_back(std::move(b));
            current = &g_books.back();
        }
    }

    for(BookStat &b : g_books) normalize_days(b.days);
    std::stable_sort(g_session_log.begin(), g_session_log.end(),
                     [](const DayStat &a, const DayStat &b) { return a.day < b.day; });
    if(g_session_log.size() > kMaxSessionLog)
        g_session_log.erase(g_session_log.begin(),
                            g_session_log.begin() +
                                (std::ptrdiff_t)(g_session_log.size() - kMaxSessionLog));
    rebuild_days();
    g_loaded = true;
}

bool load() {
    if(g_loaded) return true;
    // 上次写一半断电:有 .tmp 没正文就把它搬回来。
    const std::string path = g_settings.stats_path();
    if(!file_exists(path)) {
        const std::string tmp = path + ".tmp";
        if(file_exists(tmp)) rename(tmp.c_str(), path.c_str());
    }
    if(!file_exists(path)) {
        g_loaded = true;
        invalidate();
        return false;
    }
    read_file();
    invalidate();
    return true;
}

std::vector<DayStat> eligible_days() {
    std::vector<DayStat> out;
    const uint64_t goal = goal_ms();
    for(const DayStat &d : g_days)
        if(d.ms >= goal) out.push_back(d);
    return out;
}

void rebuild_summary() {
    Summary c;
    c.ref_day = today_ordinal();
    c.goal_ms = goal_ms();

    for(const BookStat &b : g_books) {
        c.total += b.total_ms;
        if(b.completed) c.finished++;
    }

    const std::vector<DayStat> eligible = eligible_days();
    c.goal_days = (uint32_t)eligible.size();
    if(!eligible.empty()) {
        c.max_streak = 1;
        uint32_t run = 1;
        for(size_t i = 1; i < eligible.size(); ++i) {
            run = (eligible[i].day == eligible[i - 1].day + 1) ? run + 1 : 1;
            c.max_streak = std::max(c.max_streak, run);
        }
        // 今天还没读到(或者只读到昨天)—— 连续记录仍然活着,不算断。
        const uint32_t last = eligible.back().day;
        if(c.ref_day != 0 && (last == c.ref_day || last + 1 == c.ref_day)) {
            c.cur_streak = 1;
            for(size_t i = eligible.size() - 1; i > 0; --i) {
                if(eligible[i].day != eligible[i - 1].day + 1) break;
                c.cur_streak++;
            }
        }
    }

    if(c.ref_day != 0) {
        const uint32_t start7 = c.ref_day >= 6 ? c.ref_day - 6 : 0;
        const uint32_t start30 = c.ref_day >= 29 ? c.ref_day - 29 : 0;
        for(const DayStat &d : g_days) {
            if(d.day == c.ref_day) c.today = d.ms;
            if(d.day >= start7 && d.day <= c.ref_day) c.recent7 += d.ms;
            if(d.day >= start30 && d.day <= c.ref_day) c.recent30 += d.ms;
        }
    }

    c.valid = true;
    g_summary = c;
}

void need_summary() {
    if(!g_summary.valid || g_summary.ref_day != today_ordinal() || g_summary.goal_ms != goal_ms())
        rebuild_summary();
}

}  // namespace

// ================================================================ 时间小工具

// Howard Hinnant,days_from_civil:公历 → 1970-01-01 起的天数。
int32_t days_from_civil(int year, unsigned month, unsigned day) {
    year -= month <= 2;
    const int era = (year >= 0 ? year : year - 399) / 400;
    const unsigned yoe = (unsigned)(year - era * 400);
    const unsigned doy = (153 * (month + (month > 2 ? -3u : 9u)) + 2) / 5 + day - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int)doe - 719468;
}

void civil_from_days(int32_t z, int &year, unsigned &month, unsigned &day) {
    z += 719468;
    const int era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = (unsigned)(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    year = (int)yoe + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    day = doy - (153 * mp + 2) / 5 + 1;
    month = mp < 10 ? mp + 3 : mp - 9;
    year += (month <= 2);
}

bool clock_valid(uint32_t epoch) { return epoch >= kClockValidFrom; }

uint32_t day_ordinal(uint32_t epoch) {
    if(!clock_valid(epoch)) return 0;
    const time_t t = (time_t)epoch;
    struct tm tm {};
    if(!localtime_r(&t, &tm)) return 0;
    return (uint32_t)days_from_civil(tm.tm_year + 1900, (unsigned)tm.tm_mon + 1,
                                    (unsigned)tm.tm_mday);
}

uint32_t ordinal_for_date(int year, unsigned month, unsigned day) {
    if(month < 1 || month > 12 || day < 1 || day > days_in_month(year, month)) return 0;
    const int32_t d = days_from_civil(year, month, day);
    return d < 0 ? 0 : (uint32_t)d;
}

void date_from_ordinal(uint32_t ordinal, int &year, unsigned &month, unsigned &day) {
    civil_from_days((int32_t)ordinal, year, month, day);
}

int weekday_from_ordinal(uint32_t ordinal) {
    // 1970-01-01 是周四。0 = 周一,所以往后挪 3。
    return (int)((ordinal + 3) % 7);
}

unsigned days_in_month(int year, unsigned month) {
    static const unsigned kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if(month < 1 || month > 12) return 0;
    if(month == 2 && ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0)) return 29;
    return kDays[month - 1];
}

uint32_t today_ordinal() { return day_ordinal(now_epoch()); }

// ================================================================ 生命周期

void begin_session(const std::string &path, const std::string &title, const std::string &author,
                   int pct) {
    load();
    if(path.empty()) return;
    if(g_active.on) end_session();

    const size_t idx = get_or_create(path, title, author);
    touch_book(idx);
    BookStat &b = g_books[0];
    g_active.start_pct = b.last_pct;
    g_active.start_completed = b.completed;
    b.last_pct = clamp_pct(pct);
    if(b.last_pct >= 100) b.completed = true;
    update_read_time(b, now_epoch());

    g_active.on = true;
    g_active.book = 0;
    g_active.last_ms = now_ms();
    g_active.accumulated = 0;
    mark_dirty();
}

void note_activity() {
    if(!g_active.on || g_active.book >= g_books.size()) return;
    const uint32_t now = now_ms();
    const uint64_t credited = std::min<uint64_t>(now - g_active.last_ms, kMaxGapMs);
    if(credited > 0) {
        BookStat &b = g_books[g_active.book];
        b.total_ms += credited;
        g_active.accumulated += credited;
        const uint32_t t = reference_time(now_epoch(), b.last_read_at);
        record_day(b, t, credited);
        update_read_time(b, t);
        mark_dirty();
    }
    g_active.last_ms = now;
}

void tick() {
    // 没 load 过就说明还没进过阅读页,不必为每 5ms 一次的调用去读文件。
    if(!g_loaded || !g_active.on) return;
    const uint32_t now = now_ms();
    if(now - g_active.last_ms >= kHeartbeatMs) note_activity();
    if(g_dirty && g_active.on && now - g_dirty_since >= kCheckpointMs &&
       (g_save_attempt_at == 0 || now - g_save_attempt_at >= kCheckpointRetryMs)) {
        write_file();
    }
}

void update_progress(int pct, bool completed) {
    if(!g_active.on || g_active.book >= g_books.size()) return;
    BookStat &b = g_books[g_active.book];
    const uint8_t want = clamp_pct(pct);
    const bool completion_changed = !b.completed && (completed || want >= 100);
    if(b.last_pct == want && !completion_changed) return;

    b.last_pct = want;
    if(completed || want >= 100) b.completed = true;
    update_read_time(b, now_epoch());
    if(completion_changed && b.completed_at == 0) b.completed_at = b.last_read_at;
    mark_dirty();
}

void end_session() {
    if(!g_active.on || g_active.book >= g_books.size()) {
        g_active = {};
        g_last_snapshot = {};
        return;
    }

    note_activity();

    BookStat &b = g_books[g_active.book];
    const bool counted = g_active.accumulated >= kMinSessionMs;
    const uint32_t session_ms =
        g_active.accumulated > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)g_active.accumulated;
    if(counted) {
        b.sessions++;
        b.last_session_ms = session_ms;
        const uint32_t t = reference_time(now_epoch(), b.last_read_at);
        if(clock_valid(t)) append_session_log(day_ordinal(t), session_ms);
        mark_dirty();
    }

    g_last_snapshot = {};
    g_last_snapshot.valid = true;
    g_last_snapshot.serial = ++g_serial;
    g_last_snapshot.path = b.path;
    g_last_snapshot.session_ms = session_ms;
    g_last_snapshot.counted = counted;
    g_last_snapshot.completed_this_session = !g_active.start_completed && b.completed;
    g_last_snapshot.start_pct = g_active.start_pct;
    g_last_snapshot.end_pct = b.last_pct;

    g_active = {};
    if(g_dirty) write_file();
}

bool in_session() { return g_active.on; }
const SessionSnapshot &last_session() { return g_last_snapshot; }

// ================================================================ 读数据

const std::vector<BookStat> &books() {
    load();
    return g_books;
}

const std::vector<DayStat> &reading_days() {
    load();
    return g_days;
}

const std::vector<DayStat> &session_log() {
    load();
    return g_session_log;
}

const BookStat *find_book(const std::string &path) {
    load();
    const size_t idx = find_index(path);
    return idx < g_books.size() ? &g_books[idx] : nullptr;
}

const DayStat *find_day(const std::vector<DayStat> &days, uint32_t day) {
    if(day == 0) return nullptr;
    auto it = std::lower_bound(days.begin(), days.end(), day,
                               [](const DayStat &d, uint32_t v) { return d.day < v; });
    return (it != days.end() && it->day == day) ? &*it : nullptr;
}

uint32_t books_started() {
    load();
    return (uint32_t)g_books.size();
}

uint32_t books_finished() {
    load();
    need_summary();
    return g_summary.finished;
}

uint64_t total_ms() {
    load();
    need_summary();
    return g_summary.total;
}

uint64_t today_ms() {
    load();
    need_summary();
    return g_summary.today;
}

uint64_t recent_ms(int days) {
    load();
    if(days <= 0) return 0;
    need_summary();
    if(days <= 7) return g_summary.recent7;
    if(days <= 30) return g_summary.recent30;
    if(g_summary.ref_day == 0) return 0;
    const uint32_t start = g_summary.ref_day >= (uint32_t)days - 1
                               ? g_summary.ref_day - ((uint32_t)days - 1)
                               : 0;
    uint64_t total = 0;
    for(const DayStat &d : g_days)
        if(d.day >= start && d.day <= g_summary.ref_day) total += d.ms;
    return total;
}

uint32_t goal_days() {
    load();
    need_summary();
    return g_summary.goal_days;
}

uint32_t current_streak_days() {
    load();
    need_summary();
    return g_summary.cur_streak;
}

uint32_t max_streak_days() {
    load();
    need_summary();
    return g_summary.max_streak;
}

int goal_minutes() { return g_settings.daily_goal_minutes(); }

// ================================================================ 改数据

bool adjust_book_time(const std::string &path, uint32_t day, int64_t delta_ms) {
    load();
    if(day == 0 || delta_ms == 0) return false;
    const size_t idx = find_index(path);
    if(idx >= g_books.size()) return false;

    BookStat &b = g_books[idx];
    if(delta_ms > 0) {
        add_ms(b.days, day, (uint64_t)delta_ms);
        b.total_ms += (uint64_t)delta_ms;
    } else {
        const uint64_t want = (uint64_t)(-delta_ms);
        auto it = std::lower_bound(b.days.begin(), b.days.end(), day,
                                   [](const DayStat &d, uint32_t v) { return d.day < v; });
        if(it == b.days.end() || it->day != day || it->ms < want || b.total_ms < want)
            return false;
        it->ms -= want;
        if(it->ms == 0) b.days.erase(it);
        b.total_ms -= want;
    }
    rebuild_days();
    mark_dirty();
    return write_file();
}

bool remove_book(const std::string &path) {
    load();
    const size_t idx = find_index(path);
    if(idx >= g_books.size()) return false;

    g_books.erase(g_books.begin() + (std::ptrdiff_t)idx);
    if(g_active.on) {
        if(g_active.book == idx) g_active = {};
        else if(g_active.book > idx) g_active.book--;
    }
    // 这本书的天数从合并视图里一起退掉 —— 没有书认领的时长在我们这儿不存在
    // (上游那份 legacyReadingDays 只在旧格式迁移时有内容)。
    rebuild_days();
    mark_dirty();
    return write_file();
}

bool rename_book(const std::string &old_path, const std::string &new_path) {
    load();
    if(old_path.empty() || new_path.empty() || old_path == new_path) return false;
    const size_t old_idx = find_index(old_path);
    if(old_idx >= g_books.size()) return false;

    const size_t new_idx = find_index(new_path);
    if(new_idx < g_books.size()) {
        // 新路径上已经有一本了:旧的这条并进去没有正解,直接丢掉 —— 该留的是已经
        // 在新路径上的那份。正开着的那本书要跟着下标挪位。
        g_books.erase(g_books.begin() + (std::ptrdiff_t)old_idx);
        if(g_active.on) {
            if(g_active.book == old_idx) g_active = {};
            else if(g_active.book > old_idx) g_active.book--;
        }
    } else {
        g_books[old_idx].path = new_path;
    }
    rebuild_days();
    mark_dirty();
    return write_file();
}

void reset() {
    load();
    g_books.clear();
    g_days.clear();
    g_session_log.clear();
    g_active = {};
    g_last_snapshot = {};
    g_serial = 0;
    g_last_known_at = 0;
    mark_dirty();
    write_file();
}

}  // namespace stats
