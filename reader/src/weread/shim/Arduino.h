#pragma once

// 固件是 Arduino 环境,这儿给它一个最小替身。微信读书那套库只用到 String、
// millis()、delay()、random() 这四样,不必真把 Arduino 搬来。

#include <cstddef>
#include <cstdint>
#include <string>

// 上游把 Arduino 的 String 当字符串用(c_str()/length()/clear()/reserve()…),
// std::string 全都有,直接当别名。真用到 Arduino 独有方法(如 isEmpty)时会编不过 ——
// 那是好事,当场就能发现,而不是悄悄行为不同。
using String = std::string;

// 单调毫秒。上游的会话超时、重试退避都拿它算差值。
uint32_t millis();

void delay(uint32_t ms);

// Arduino 的 random(min, max)。上游用它签请求里的随机数(rn),不是加密用途。
// 播种在 Arduino.cpp 里,用时钟 + pid 混一下。
long random(long max);
long random(long min, long max);

// ESP32 那套内存/任务查询,上游只用在 guardBookSession() 和几条调试日志里。
// guardBookSession 的意思是「堆快见底了就别再留着 TLS 会话」——设备上可用内存是
// 几百 MB 级别,阈值永远够,但判断本身得照编。
struct EspShim {
    size_t getFreeHeap() const;
    size_t getMaxAllocHeap() const;
};
extern EspShim ESP;

// FreeRTOS 的栈水位。只在 LOG_DBG 里出现(我们的 LOG_DBG 展开成 ((void)0),连
// 实参都不求值),给个常量把它撑住。
size_t uxTaskGetStackHighWaterMark(void *task);
