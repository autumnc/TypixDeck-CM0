#include <Arduino.h>

#include <cstdio>
#include <ctime>
#include <cstdlib>
#include <unistd.h>

uint32_t millis() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL);
}

void delay(uint32_t ms) { usleep(ms * 1000); }

namespace {

uint32_t &seed() {
    static uint32_t s = 0;
    if(s == 0) {
        timespec ts{};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        s = (uint32_t)(ts.tv_nsec ^ (ts.tv_sec << 8)) ^ (uint32_t)getpid();
        if(s == 0) s = 0x9E3779B9u;
    }
    return s;
}

// xorshift32。不追求密码学强度:上游是拿它当请求签名里的随机数用的,而真正的
// 随机性由服务器那边的 token 决定。
uint32_t next() {
    uint32_t &s = seed();
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    return s;
}

}  // namespace

long random(long max) { return max <= 0 ? 0 : (long)(next() % (uint32_t)max); }

long random(long min, long max) {
    if(max <= min) return min;
    return min + random(max - min);
}

namespace {

// /proc/meminfo 的 MemAvailable。guardBookSession() 每换一个阶段会问一次,犯不着每次
// 都去开文件 —— 缓存一秒。
size_t available_bytes() {
    static size_t cached = 0;
    static uint32_t cached_at = 0;
    const uint32_t now = millis();
    if(cached != 0 && now - cached_at < 1000) return cached;

    size_t value = 0;
    if(FILE *f = ::fopen("/proc/meminfo", "r")) {
        char line[128];
        while(::fgets(line, sizeof(line), f)) {
            unsigned long kb = 0;
            if(::sscanf(line, "MemAvailable: %lu kB", &kb) == 1) {
                value = (size_t)kb * 1024;
                break;
            }
        }
        ::fclose(f);
    }
    // 读不到就往宽裕里报:这个数只用来决定「要不要丢掉复用的 TLS 会话」,报小了会平白
    // 退化成一请求一握手。
    if(value == 0) value = 64u * 1024 * 1024;
    cached = value;
    cached_at = now;
    return value;
}

}  // namespace

// 见 Arduino.h:上游拿这两个值跟 20 KB / 8 KB 的阈值比,决定要不要留着复用的连接。
// 真机上可用内存差着好几个数量级,这里报同一个数就够。
size_t EspShim::getFreeHeap() const { return available_bytes(); }

size_t EspShim::getMaxAllocHeap() const { return available_bytes(); }

size_t uxTaskGetStackHighWaterMark(void *) { return 8192; }

EspShim ESP;
