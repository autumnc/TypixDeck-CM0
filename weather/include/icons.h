#pragma once

#include <cstdint>
#include <string>

// 天气现象代码 → Nerd Font 天气字形。
//
// 设备字体 ~/.fonts/Go-LavaPropo-NF-R.ttf 自带整个 nf-weather 区段
// (U+E300–E3EB 共 228 个字形),所以图标是「一个字符」,零素材、零图片解码,
// 而且天然跟着主题色走。码位表见 icons.cpp。
const char *weather_glyph(int code, bool night);

// 天气现象代码 → 中文名(接口已经返回 text,这个是兜底和内部归类用)。
const char *weather_text_cn(int code);

// 现象归类,给 hero 区的柔和染色和图标选色用。
enum class WeatherMood { Sunny, Cloudy, Overcast, Rain, Thunder, Snow, Sleet, Fog, Haze, Dust, Hot, Cold, Unknown };
WeatherMood weather_mood(int code);

// 罗盘缩写 → 中文("ne" → "东北")。
std::string wind_dir_cn(const std::string &compass);

// 风力等级 → 中文("3级")。
std::string wind_scale_cn(int scale);

// AQI 数值 → 等级色(国标六档)。
uint32_t aqi_color(int aqi);

// AQI 数值 → 中文等级(优/良/轻度污染/…)。
const char *aqi_category_cn(int aqi);

// 预警颜色 + 严重度 → 显示色。
uint32_t warning_color(const std::string &color, const std::string &severity);

// ISO8601 的 "2026-09-26T14:00+08:00" → "14:00";纯日期 → "09-26"。
std::string iso_hour(const std::string &iso);
// 同上但只给小时数 "14"。逐小时一排 12 格,格宽放不下 "14:00"。
std::string iso_hour_short(const std::string &iso);
std::string iso_date_md(const std::string &iso);
std::string iso_date_ymd(const std::string &iso);
// 相对今天:0=今天,1=明天,2=后天,其余给星期几。weekday 从 ISO 日期算。
std::string day_label(const std::string &iso, const std::string &today_iso);
