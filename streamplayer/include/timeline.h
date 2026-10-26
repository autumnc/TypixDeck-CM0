#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

// 把一路流的 TS PTS 时钟换算成 Emby/Jellyfin 的绝对 ticks。每次重启流(含向后跳转)
// 都要 reset。刻意不用 time_t、墙钟或 32 位计数器 —— 设备上这些都是坑。
class PlaybackTimeline {
public:
    // duration <= 0 表示未知。非法的 start 会被夹到合法区间。
    void reset(int64_t start, int64_t duration) {
        duration_ = std::max<int64_t>(0, duration);
        start_ = std::max<int64_t>(0, start);
        if (duration_ > 0) start_ = std::min(start_, duration_);
        ticks_ = start_;
        origin_ = latest_pts_ = 0;
        has_origin_ = explicit_origin_ = has_time_ = false;
    }

    // 优先用第一个有效的 ID_START_TIME,而不是回退到首个采样 PTS。迟到的标识可以
    // 纠正回退值,但绝不把本路流往回拉;重复的标识不能顶掉已确立的显式基准。
    void set_origin(double pts) {
        if (!valid(pts) || explicit_origin_) return;
        origin_ = pts;
        has_origin_ = explicit_origin_ = true;
        if (has_time_) recalculate();
    }

    // 返回 true 表示接受了一个有限非负的采样 —— 哪怕暂停、比上一个小、或已被夹到
    // 媒体时长上。
    bool update(double pts) {
        if (!valid(pts)) return false;
        if (!has_origin_) { origin_ = pts; has_origin_ = true; }
        if (!has_time_ || pts > latest_pts_) latest_pts_ = pts;
        has_time_ = true;
        recalculate();
        return true;
    }

    int64_t ticks() const { return ticks_; }
    bool has_time() const { return has_time_; }

private:
    static bool valid(double pts) { return std::isfinite(pts) && pts >= 0; }

    void recalculate() {
        const int64_t limit = duration_ > 0 ? duration_ : std::numeric_limits<int64_t>::max();
        const int64_t available = limit - start_;
        const long double elapsed = std::max<long double>(0,
            static_cast<long double>(latest_pts_) - static_cast<long double>(origin_));
        const long double offset = std::round(elapsed * 10000000.0L);
        // 先比较再转 int64_t。上游跑在 MIPS 上(那里 long double 可能只有 double 精度):
        // INT64_MAX 本身会舍入到 2^63,先转型再夹就会踩未定义行为。
        int64_t candidate = limit;
        if (std::isfinite(offset) && offset < static_cast<long double>(available))
            candidate = start_ + static_cast<int64_t>(offset);
        ticks_ = std::max(ticks_, candidate);
    }

    int64_t start_ = 0, duration_ = 0, ticks_ = 0;
    double origin_ = 0, latest_pts_ = 0;
    bool has_origin_ = false, explicit_origin_ = false, has_time_ = false;
};
