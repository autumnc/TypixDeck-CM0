#include "battery.h"

#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {

int read_percent(const std::string &path) {
    FILE *f = fopen(path.c_str(), "rb");
    if(f == nullptr) return -1;
    char buf[32] = {0};
    const size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    if(n == 0) return -1;
    const int value = atoi(buf);
    if(value < 0 || value > 100) return -1;
    return value;
}

}  // namespace

bool battery_level(const std::string &path, int &out_percent) {
    if(!path.empty()) {
        const int value = read_percent(path);
        if(value >= 0) {
            out_percent = value;
            return true;
        }
    }
    // 设备上电量计的名字换过好几轮(stc3117-battery / battery),写死一个就会在换代
    // 后静默失去电量显示。挨个试,谁先给出合法读数就用谁。
    static const char *const kFallbacks[] = {
        "/sys/class/power_supply/stc3117-battery/capacity",
        "/sys/class/power_supply/battery/capacity",
        "/sys/class/power_supply/BAT0/capacity",
    };
    for(const char *candidate : kFallbacks) {
        if(path == candidate) continue;
        const int value = read_percent(candidate);
        if(value >= 0) {
            out_percent = value;
            return true;
        }
    }
    return false;
}
