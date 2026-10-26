#pragma once

#include <map>
#include <string>

#include "qweather.h"

// 取数结果的落盘缓存。存的是 6 份**原始响应体**,不是解析后的结构 ——
// 加载时重跑 qweather.cpp 里那套 parse_*,所以解析逻辑改了缓存自动跟着变,
// 不用维护一份「结构体 ↔ JSON」的双向映射。
//
// 落盘位置 ~/.typix-weather/cache.json,按城市名索引 —— 加/删/换序城市都不会错位。
// 读写复用共享树的 safe_write_file() / read_whole_file()(原子写 + 自动建目录)。

struct CacheEntry {
    long long fetchedAt = 0;   // 取数成功的 UNIX 秒
    QwRaw raw;
};

std::string cache_path();   // ~/.typix-weather/cache.json

bool cache_save(const std::map<std::string, CacheEntry> &entries);

// 读不出来(没文件 / 空 / 截断 / version 不符 / 缺 current)一律返回空 map,
// 不抛异常也不返回半截数据 —— 缓存读坏了大不了重新取一次。
std::map<std::string, CacheEntry> cache_load();
