#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "stats_store.h"

// 成就。指标、档位、解锁与去重逻辑照搬上游 CrossPoint 的 AchievementsStore,
// 标题和说明改成中文写死在表里(上游走 I18N 的 StrId,我们只有一种语言)。
//
// 状态单独一份文件,和阅读时长解耦:统计被清零了成就还在,反过来也一样。
namespace achievements {

enum class Metric {
    BooksStarted,
    BooksFinished,
    Sessions,
    TotalMs,
    GoalDays,
    MaxGoalStreak,
    Bookmarks,
    MaxSessionMs,
};

struct View {
    std::string title;
    std::string desc;
    uint64_t progress = 0;
    uint64_t target = 0;
    bool unlocked = false;
    uint32_t unlocked_at = 0;
};

// 从统计那边同步计数、重算成就、该解锁的解锁。进统计页时和每次会话结束后调。
void reconcile();
// 一次阅读会话结束。snapshot 是 stats::last_session()。
void record_session(const stats::SessionSnapshot &snapshot);
void record_bookmark();

std::vector<View> views();
int unlocked_count();
int total_count();

bool has_pending();
// 取走一条待弹的解锁提示,没有就给空串。
std::string pop_message();

// 全部清零(统计那边也要 reset,调用方负责)。
void reset();

}  // namespace achievements
