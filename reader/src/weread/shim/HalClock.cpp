#include "HalClock.h"

#include <sys/time.h>

HalClock halClock;

namespace {

// 和 upstream TimeUtils 的判据一致:2024 年之前的时间都不信。
constexpr time_t kMinValidEpoch = 1704067200;  // 2024-01-01T00:00:00Z

}  // namespace

void HalClock::begin() { syncState_ = hasValidTime() ? ClockSyncState::Succeeded : ClockSyncState::Idle; }

void HalClock::update() {}

time_t HalClock::nowUtc() const { return ::time(nullptr); }

bool HalClock::hasValidTime() const { return ::time(nullptr) >= kMinValidEpoch; }

bool HalClock::setUtcTime(time_t epoch) {
    if(epoch < kMinValidEpoch) return false;
    timeval tv{epoch, 0};
    if(::settimeofday(&tv, nullptr) != 0) return false;
    syncState_ = ClockSyncState::Succeeded;
    return true;
}

void HalClock::setAutoSyncEnabled(bool enabled) { (void)enabled; }

bool HalClock::requestSync() {
    const bool ok = hasValidTime();
    syncState_ = ok ? ClockSyncState::Succeeded : ClockSyncState::Failed;
    return ok;
}
