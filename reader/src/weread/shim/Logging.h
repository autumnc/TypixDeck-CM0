#pragma once

// 上游的 Logging.h 挂在 HardwareSerial 上,这边直接打到 stderr —— 设备上跑的时候
// 只有这一条能看到微信读书那套状态机内部在干什么。
//
// 上游默认 LOG_LEVEL=0(只留 ERR/INF,DBG 整条编掉)。这边一样把 LOG_DBG 丢掉:
// 它在本库里有几百处,开着会把串口刷满,而且都是逐字段的解析细节。

#include <cstdio>

#define LOG_ERR(origin, format, ...) std::fprintf(stderr, "[WR/ERR] " format "\n", ##__VA_ARGS__)
#define LOG_INF(origin, format, ...) std::fprintf(stderr, "[WR] " format "\n", ##__VA_ARGS__)
#define LOG_DBG(origin, format, ...) ((void)0)
