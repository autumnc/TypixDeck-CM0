#pragma once

#include <cstdint>
#include <string>
#include <vector>

// 阅读数据层。数据模型和聚合算法照搬上游 CrossPoint 的 ReadingStatsStore,ESP32
// 那套(文件抽象、内存回收、旧格式迁移、书籍指纹)丢掉,落盘换成一行一条的纯文本
// —— 数据是我们自己写自己读的,没有和别的程序交换的需要,`cat` 出来就能看比
// JSON 划算。
//
// 位置和上游一样,记的是「什么时候读了多久」而不是页码:阅读时长按天聚合,一天
// 的边界按设备本地时区切(上游因为没有 tz 数据用的是固定偏移,我们直接用
// localtime_r)。
namespace stats {

// 本地日序:1970-01-01 起的天数。0 是无效值(上游也拿 0 当哨兵)。
struct DayStat {
    uint32_t day = 0;
    uint64_t ms = 0;
};

struct BookStat {
    std::string path;
    std::string title;
    std::string author;
    std::vector<DayStat> days;  // 按 day 升序,同一本按天分
    uint64_t total_ms = 0;
    uint32_t sessions = 0;
    uint32_t last_session_ms = 0;
    uint32_t first_read_at = 0;  // epoch 秒
    uint32_t last_read_at = 0;
    uint32_t completed_at = 0;
    uint8_t last_pct = 0;
    uint8_t chapter_pct = 0;
    bool completed = false;
};

// 一次阅读会话结束时的快照。成就那边按 snapshot.serial 去重,所以只有 end_session()
// 产生的这一份是权威的。
struct SessionSnapshot {
    bool valid = false;
    uint32_t serial = 0;
    std::string path;
    uint32_t session_ms = 0;
    bool counted = false;  // 够长,计入「阅读次数」
    bool completed_this_session = false;
    uint8_t start_pct = 0;
    uint8_t end_pct = 0;
};

// ---------------------------------------------------------------- 时间小工具
//
// 日序的正反换算用的是 Howard Hinnant 的 days_from_civil(公历,和上游同一套
// 算法),这样「第几天的本地日期」和「那个日期是星期几」不需要任何时区数据库。

// 2024-01-01 UTC+14。比这早的时间戳一律当成时钟没对上。
constexpr uint32_t kClockValidFrom = 1704016800u;

bool clock_valid(uint32_t epoch);
// 无效时钟给 0。
uint32_t day_ordinal(uint32_t epoch);
uint32_t ordinal_for_date(int year, unsigned month, unsigned day);
void date_from_ordinal(uint32_t ordinal, int &year, unsigned &month, unsigned &day);
int weekday_from_ordinal(uint32_t ordinal);  // 0 = 周一
unsigned days_in_month(int year, unsigned month);
// 今天。时钟没对上给 0。
uint32_t today_ordinal();

// ---------------------------------------------------------------- 生命周期
//
// 第一次访问时自己 load 一次,不用调用方记得初始化。落了盘之后每次改动都
// 写整个文件 —— 文件只有几 KB,写一次比追踪增量省心。

// 书架点开一本书。同一个会话内换书会先把上一本 end 掉。path 为空直接忽略。
void begin_session(const std::string &path, const std::string &title, const std::string &author,
                   int pct);
// 有一次「人还在」的证据(按键、翻页)。把距上次证据的时间记到账上。
void note_activity();
// 主循环每圈调。空闲满 60 秒补记一次心跳,顺带按 10 分钟一次落盘。
void tick();
// 进度变了(翻页、跳章、读完)。同一个值重复报是空操作。
void update_progress(int pct, bool completed);
// 离开阅读页 / 退出。留下 last_session() 给成就那边结算,顺便落一次盘。
void end_session();

bool in_session();
const SessionSnapshot &last_session();

// ---------------------------------------------------------------- 读数据

const std::vector<BookStat> &books();
const std::vector<DayStat> &reading_days();   // 全部书按天合并
const std::vector<DayStat> &session_log();    // 最近 256 次够长的会话
// 按路径找。找不到给 nullptr。
const BookStat *find_book(const std::string &path);
// 在按天升序的序列里查一天。找不到给 nullptr。
const DayStat *find_day(const std::vector<DayStat> &days, uint32_t day);

uint32_t books_started();
uint32_t books_finished();
uint64_t total_ms();
uint64_t today_ms();
uint64_t recent_ms(int days);          // 含今天,近 7 / 30 天走缓存
uint32_t goal_days();                  // 达成每日目标的累计天数
uint32_t current_streak_days();        // 连续达标到今天(或昨天)的天数
uint32_t max_streak_days();
int goal_minutes();                    // 每日目标,来自设置

// ---------------------------------------------------------------- 改数据

// 手工加减某一本书某一天的时长。减到 0 就把那天删掉。越界(要减的比有的多)
// 返回 false,不动数据。
bool adjust_book_time(const std::string &path, uint32_t day, int64_t delta_ms);
// 连书一起删。它的天数从合并视图里跟着消失,已经算进去的总时长不再回退
// (上游也是这样:历史是发生过的)。
bool remove_book(const std::string &path);
// 书架改了名:把书的那份历史认到新路径上,不然改名之后这本书在统计里就成了「没
// 读过」,而旧路径那条永远点不开。新路径已经有记录了(两本并成一本)就把旧的丢
// 掉 —— 合并两段历史没有正解,已经在新路径上的那条更可信。返回是否动过。
bool rename_book(const std::string &old_path, const std::string &new_path);

// 全部清零。成就那边要一起 reset,调用方负责。
void reset();

}  // namespace stats
