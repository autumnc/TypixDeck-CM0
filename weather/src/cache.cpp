#include "cache.h"

#include <cstdlib>

#include "config.h"       // weather_data_dir()
#include "json_parser.h"
#include "safe_file.h"    // read_whole_file / safe_write_file

namespace {

// 缓存结构变了就把这个数加一,旧文件会被当成读不出来直接丢掉重取。
constexpr int kCacheVersion = 1;

// 分片的键名 ↔ QwRaw 里的字段。两边顺序一一对应,别单独改一边。
struct PartName {
    const char *key;
    std::string QwRaw::*field;
};

const PartName kParts[] = {
    {"current", &QwRaw::current},
    {"hourly", &QwRaw::hourly},
    {"daily", &QwRaw::daily},
    {"air", &QwRaw::air},
    {"indices", &QwRaw::indices},
    {"warning", &QwRaw::warning},
};

}  // namespace

std::string cache_path() { return weather_data_dir() + "/cache.json"; }

bool cache_save(const std::map<std::string, CacheEntry> &entries) {
    JsonValue root;
    root["version"] = JsonValue(kCacheVersion);

    JsonValue &cities = root["cities"];
    for(const auto &kv : entries) {
        JsonValue e;
        // fetched_at 存字符串,不存数字。JsonValue 只有 double/int 两个数值构造
        // (long long 会撞上二义性),而它的 serialize() 对超 ±1e9 的数走 "%g"
        // —— 默认 6 位有效数字,UNIX 时间戳(1.7e9)会被磨成 1.75574e+09,
        // 一趟往返就丢掉十几分钟。字符串没有这个问题。
        e["fetched_at"] = JsonValue(std::to_string(kv.second.fetchedAt));
        for(const PartName &p : kParts) {
            const std::string &body = kv.second.raw.*(p.field);
            if(!body.empty()) e[p.key] = JsonValue(body);
        }
        cities[kv.first] = e;
    }

    return safe_write_file(cache_path(), root.serialize());
}

std::map<std::string, CacheEntry> cache_load() {
    std::map<std::string, CacheEntry> out;

    const std::string text = read_whole_file(cache_path());
    if(text.empty()) return out;

    const JsonValue root = JsonValue::parse(text);
    if(!root.isObject()) return out;
    if(root["version"].asInt(0) != kCacheVersion) return out;

    const JsonValue &cities = root["cities"];
    if(!cities.isObject()) return out;

    for(size_t i = 0; i < cities.memberKeys.size(); ++i) {
        const std::string &name = cities.memberKeys[i];
        const JsonValue &e = cities.memberValues[i];
        if(name.empty() || !e.isObject()) continue;

        CacheEntry entry;
        entry.fetchedAt = atoll(e["fetched_at"].asString().c_str());
        if(entry.fetchedAt <= 0) continue;

        for(const PartName &p : kParts)
            entry.raw.*(p.field) = e[p.key].asString();

        // current 是还原时的必需项,缺了这份缓存没用;逐小时/预报那几个缺了只是
        // 那一页空着,还是能显示别的。
        if(entry.raw.current.empty()) continue;

        out[name] = entry;
    }
    return out;
}
