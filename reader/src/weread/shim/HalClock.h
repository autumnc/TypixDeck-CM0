#pragma once

// 上游 HalClock 管的是 RTC + SNTP 同步(见 lib/hal/HalClock.h)。设备这边时间由
// 板载 RTC 开机时写进系统时钟,再由 chrony 校准,所以这边只读系统时钟。
//
// 微信读书那套只用两处:开始同步前 requestSync(),以及拿 syncState() 判断
// 是否因为对时失败而退回。

#include <cstdint>
#include <ctime>

enum class ClockSyncState : uint8_t {
    Idle,
    Syncing,
    Succeeded,
    Failed,
};

class HalClock {
public:
    void begin();
    void update();

    time_t nowUtc() const;
    bool hasValidTime() const;
    bool setUtcTime(time_t epoch);

    void setAutoSyncEnabled(bool enabled);
    // 系统时钟已经是对的,就没什么可同步的 —— 只报一个状态出去。时钟不可信
    // (比如还没对过时)才报 Failed,让上层按上游的路径退回去。
    bool requestSync();
    ClockSyncState syncState() const { return syncState_; }

private:
    ClockSyncState syncState_ = ClockSyncState::Idle;
};

extern HalClock halClock;
