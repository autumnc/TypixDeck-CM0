#pragma once

#include <string>
#include <vector>

// 和风天气 v1 的响应里数值一律是 {"value":..,"unit":".."} 的对象(v7 那套是扁平
// 的 "temp":"26"),统一在这里收成裸 double + 单位字符串。

struct CurrentWeather {
    bool valid = false;
    double temp = 0;
    std::string tempUnit = "°C";
    double feelsLike = 0;
    std::string feelsUnit;
    int humidity = -1;          // 0-100(%)
    std::string text;
    int code = 0;
    double windSpeed = 0;
    std::string windSpeedUnit;
    std::string windDir;        // 罗盘缩写 n/ne/e/...
    int windScale = -1;         // 蒲福风力等级
    double pressure = 0;
    std::string pressureUnit;
    double visibility = 0;
    std::string visibilityUnit;
    double precip = 0;
    std::string precipUnit;
    double cloud = -1;          // 0-100(%)
    double uvIndex = -1;
    double dewPoint = 0;
    std::string dewUnit;
    std::string obsTime;        // ISO8601
};

struct HourlyForecast {
    std::string time;           // ISO8601
    std::string text;
    int code = 0;
    double temp = 0;
    double pop = -1;            // 降水概率(%)
    std::string windDir;
    int windScale = -1;
};

struct DailyForecast {
    std::string date;           // ISO8601(当地零点)
    std::string text;           // 白天现象
    std::string textNight;
    int code = 0;
    int codeNight = 0;
    double tempMax = 0, tempMin = 0;
    double humidity = -1;
    double pop = -1;
    std::string windDir;
    int windScale = -1;
    double uv = -1;
    std::string sunrise, sunset;
    std::string moonPhase;
};

struct AirQuality {
    bool valid = false;
    int aqi = -1;
    std::string aqiDisplay;
    std::string category;
    std::string primary;        // 主要污染物中文名
    double pm2p5 = -1, pm10 = -1, no2 = -1, so2 = -1, co = -1, o3 = -1;
};

struct LifeIndex {
    int type = 0;
    std::string name;
    std::string category;
    int level = 0;
    std::string text;
};

struct WeatherWarning {
    std::string id;
    std::string title;
    std::string severity;       // minor/moderate/severe/extreme
    std::string color;          // blue/yellow/orange/red/...
    std::string typeName;
    std::string text;
    std::string sender;
    std::string pubTime;
};

struct CityWeather {
    std::string name;           // 显示名(来自 cities.tsv)
    double lat = 0, lon = 0;

    CurrentWeather current;
    std::vector<HourlyForecast> hourly;
    std::vector<DailyForecast> daily;
    AirQuality air;
    std::vector<LifeIndex> indices;
    std::vector<WeatherWarning> warnings;

    std::string updatedAt;      // 本机取数成功的时刻,由 fetchedAt 推出来给界面看
    long long fetchedAt = 0;    // 同一时刻的 UNIX 秒,0 = 从没取过。缓存判新旧用这个。
    std::string error;          // 非空 = 这次取数失败(接不上网/认证不过)
    bool fetched = false;       // 至少成功取过一次
};
