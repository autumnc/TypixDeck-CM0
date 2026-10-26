#pragma once

// 固件里 SETTINGS 是 CrossPointSettings 的单例(见 src/CrossPointSettings.h),
// 上游的 src/util/TimeUtils.cpp 只从它拿一个字段:本地时区偏移,单位是十五分钟,
// 编码 offsetQ = 48 + 时区*4(48 = UTC+0)。
//
// 我们这边没有那份设置(时区就是系统时区),给个固定值即可。默认东八区。

#include <cstdint>

struct CrossPointSettings {
    uint8_t clockUtcOffsetQ = 48 + 8 * 4;
};

inline CrossPointSettings &crosspoint_settings() {
    static CrossPointSettings s;
    return s;
}

#define SETTINGS crosspoint_settings()
