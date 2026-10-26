#pragma once

#include <string>
#include <vector>

struct City {
    std::string name;           // 界面显示名
    double lat = 0, lon = 0;
};

std::string cities_path();                    // ~/.typix-weather/cities.tsv
std::vector<City> cities_load();              // 空文件 → 内置默认(泉州)
bool cities_save(const std::vector<City> &cities);

// 内置常用城市,给「添加城市」浮层做快速选择;也能按拼音/中文前缀匹配。
struct BuiltinCity {
    const char *name;           // 中文名
    const char *pinyin;         // 全拼(小写)
    double lat, lon;
};
const std::vector<BuiltinCity> &builtin_cities();

// 按前缀筛内置表(中文名或拼音前缀),limit 条。
std::vector<City> builtin_match(const std::string &prefix, int limit);
