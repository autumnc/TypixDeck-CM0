#include "icons.h"

#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>

namespace {

// 和风天气现象代码 → Nerd Font 天气字形码位。
//
// 这几个码位全部实测存在于设备字体 Go-LavaPropo-NF-R.ttf 的 cmap 里
// (nf-weather 区段 U+E300–E3EB,共 228 个字形),用 fontTools 查过。
// 加新图标前先确认字体真的有那个码位,否则界面上是一片豆腐。
constexpr uint32_t kSunny         = 0xE30D;  // weather-day_sunny
constexpr uint32_t kSunnyOvercast = 0xE30C;  // weather-day_sunny_overcast
constexpr uint32_t kCloudyDay     = 0xE302;  // weather-day_cloudy
constexpr uint32_t kCloud         = 0xE33D;  // weather-cloud
constexpr uint32_t kCloudHigh     = 0xE376;  // weather-day_cloudy_high
constexpr uint32_t kNightClear    = 0xE32B;  // weather-night_clear
constexpr uint32_t kNightCloudy   = 0xE32E;  // weather-night_cloudy
constexpr uint32_t kNightPartly   = 0xE37B;  // weather-night_partly_cloudy
constexpr uint32_t kNightAltPart  = 0xE379;  // weather-night_alt_partly_cloudy
constexpr uint32_t kShowers       = 0xE309;  // weather-day_showers
constexpr uint32_t kNightShowers  = 0xE334;  // weather-night_showers
constexpr uint32_t kStormShowers  = 0xE30E;  // weather-day_storm_showers
constexpr uint32_t kHail          = 0xE314;  // weather-hail
constexpr uint32_t kSprinkle      = 0xE30B;  // weather-day_sprinkle
constexpr uint32_t kRain          = 0xE318;  // weather-rain
constexpr uint32_t kRainMix       = 0xE316;  // weather-rain_mix
constexpr uint32_t kSnow          = 0xE31A;  // weather-snow
constexpr uint32_t kSnowWind      = 0xE35E;  // weather-snow_wind
constexpr uint32_t kSleet         = 0xE3AD;  // weather-sleet
constexpr uint32_t kFog           = 0xE313;  // weather-fog
constexpr uint32_t kDust          = 0xE35D;  // weather-dust
constexpr uint32_t kSandstorm     = 0xE37A;  // weather-sandstorm
constexpr uint32_t kSmog          = 0xE36D;  // weather-smog
constexpr uint32_t kHaze          = 0xE3AE;  // weather-day_haze
constexpr uint32_t kHot           = 0xE36B;  // weather-hot
constexpr uint32_t kCold          = 0xE36F;  // weather-snowflake_cold
constexpr uint32_t kNa            = 0xE374;  // weather-na

const char *utf8_of(uint32_t cp) {
    // 码位都在 U+E300–E3EB,全是三字节 UTF-8;不做通用编码了。
    static char buf[4];
    buf[0] = (char)(0xE0 | (cp >> 12));
    buf[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
    buf[2] = (char)(0x80 | (cp & 0x3F));
    buf[3] = 0;
    return buf;
}

struct CodeGlyph {
    int code;
    uint32_t day;
    uint32_t night;   // 0 = 这个现象不分昼夜
};

// 表照和风天气官方「天气现象代码」页。分昼夜的只有晴/多云/少云/晴间多云/阵雨/
// 阵雨夹雪/阵雪这几族 —— 其余代码本身就是昼夜通用的。
const CodeGlyph kCodes[] = {
    {100, kSunny, kNightClear},
    {101, kCloudyDay, kNightCloudy},
    {102, kSunnyOvercast, kNightPartly},
    {103, kCloudHigh, kNightAltPart},
    {104, kCloud, 0},
    {150, kNightClear, 0},
    {151, kNightCloudy, 0},
    {152, kNightPartly, 0},
    {153, kNightAltPart, 0},
    {300, kShowers, kNightShowers},
    {301, kShowers, kNightShowers},
    {302, kStormShowers, 0},
    {303, kStormShowers, 0},
    {304, kHail, 0},
    {305, kSprinkle, 0},
    {306, kRain, 0},
    {307, kRain, 0},
    {308, kRain, 0},
    {309, kSprinkle, 0},
    {310, kRain, 0},
    {311, kRain, 0},
    {312, kRain, 0},
    {313, kRainMix, 0},
    {314, kRain, 0},
    {315, kRain, 0},
    {316, kRain, 0},
    {317, kRain, 0},
    {318, kRain, 0},
    {350, kNightShowers, 0},
    {351, kNightShowers, 0},
    {399, kRain, 0},
    {400, kSnow, 0},
    {401, kSnow, 0},
    {402, kSnow, 0},
    {403, kSnowWind, 0},
    {404, kSleet, 0},
    {405, kSleet, 0},
    {406, kRainMix, 0},
    {407, kSnow, 0},
    {408, kSnow, 0},
    {409, kSnow, 0},
    {410, kSnowWind, 0},
    {456, kRainMix, 0},
    {457, kSnow, 0},
    {499, kSnow, 0},
    {500, kFog, 0},
    {501, kFog, 0},
    {502, kHaze, 0},
    {503, kSandstorm, 0},
    {504, kDust, 0},
    {507, kSandstorm, 0},
    {508, kSandstorm, 0},
    {509, kFog, 0},
    {510, kFog, 0},
    {511, kSmog, 0},
    {512, kSmog, 0},
    {513, kSmog, 0},
    {514, kFog, 0},
    {515, kFog, 0},
    {900, kHot, 0},
    {901, kCold, 0},
    {999, kNa, 0},
};

const CodeGlyph *find_code(int code) {
    for(const CodeGlyph &c : kCodes)
        if(c.code == code) return &c;
    return nullptr;
}

struct CodeText { int code; const char *text; };

const CodeText kTexts[] = {
    {100, "晴"}, {101, "多云"}, {102, "少云"}, {103, "晴间多云"}, {104, "阴"},
    {150, "晴"}, {151, "多云"}, {152, "少云"}, {153, "晴间多云"},
    {300, "阵雨"}, {301, "强阵雨"}, {302, "雷阵雨"}, {303, "强雷阵雨"},
    {304, "雷阵雨伴有冰雹"}, {305, "小雨"}, {306, "中雨"}, {307, "大雨"},
    {308, "极端降雨"}, {309, "毛毛雨"}, {310, "暴雨"}, {311, "大暴雨"},
    {312, "特大暴雨"}, {313, "冻雨"}, {314, "小到中雨"}, {315, "中到大雨"},
    {316, "大到暴雨"}, {317, "暴雨到大暴雨"}, {318, "大暴雨到特大暴雨"},
    {350, "阵雨"}, {351, "强阵雨"}, {399, "雨"},
    {400, "小雪"}, {401, "中雪"}, {402, "大雪"}, {403, "暴雪"}, {404, "雨夹雪"},
    {405, "雨雪天气"}, {406, "阵雨夹雪"}, {407, "阵雪"}, {408, "小到中雪"},
    {409, "中到大雪"}, {410, "大到暴雪"}, {456, "阵雨夹雪"}, {457, "阵雪"},
    {499, "雪"},
    {500, "薄雾"}, {501, "雾"}, {502, "霾"}, {503, "扬沙"}, {504, "浮尘"},
    {507, "沙尘暴"}, {508, "强沙尘暴"}, {509, "浓雾"}, {510, "强浓雾"},
    {511, "中度霾"}, {512, "重度霾"}, {513, "严重霾"}, {514, "大雾"},
    {515, "特强浓雾"},
    {900, "热"}, {901, "冷"}, {999, "未知"},
};

}  // namespace

const char *weather_glyph(int code, bool night) {
    const CodeGlyph *c = find_code(code);
    if(!c) return utf8_of(kNa);
    if(night && c->night) return utf8_of(c->night);
    return utf8_of(c->day);
}

const char *weather_text_cn(int code) {
    for(const CodeText &t : kTexts)
        if(t.code == code) return t.text;
    return "未知";
}

WeatherMood weather_mood(int code) {
    // 3xx 雨、4xx 雪、5xx 雾霾沙尘、9xx 特殊,和官方分段一致。
    if(code == 100) return WeatherMood::Sunny;
    if(code == 150) return WeatherMood::Sunny;
    if(code == 101 || code == 102 || code == 103 || code == 151 || code == 152 || code == 153)
        return WeatherMood::Cloudy;
    if(code == 104) return WeatherMood::Overcast;
    if(code >= 300 && code <= 399) {
        if(code == 302 || code == 303 || code == 304) return WeatherMood::Thunder;
        return WeatherMood::Rain;
    }
    if(code >= 400 && code <= 499) {
        if(code == 404 || code == 405 || code == 406 || code == 456) return WeatherMood::Sleet;
        return WeatherMood::Snow;
    }
    if(code == 502 || code == 511 || code == 512 || code == 513) return WeatherMood::Haze;
    if(code == 503 || code == 504 || code == 507 || code == 508) return WeatherMood::Dust;
    if(code == 500 || code == 501 || code == 509 || code == 510 || code == 514 || code == 515)
        return WeatherMood::Fog;
    if(code == 900) return WeatherMood::Hot;
    if(code == 901) return WeatherMood::Cold;
    return WeatherMood::Unknown;
}

std::string wind_dir_cn(const std::string &compass) {
    // 和风的 compass 给的是大写缩写("SE"),先折成小写再比。以前直接比小写,
    // 结果界面上原样印出 "SE"。
    std::string c;
    c.reserve(compass.size());
    for(char ch : compass) c.push_back((char)tolower((unsigned char)ch));
    if(c == "n") return "北";
    if(c == "nne" || c == "ne" || c == "ene") return "东北";
    if(c == "e") return "东";
    if(c == "ese" || c == "se" || c == "sse") return "东南";
    if(c == "s") return "南";
    if(c == "ssw" || c == "sw" || c == "wsw") return "西南";
    if(c == "w") return "西";
    if(c == "wnw" || c == "nw" || c == "nnw") return "西北";
    if(c == "vrb" || c.empty()) return "无持续风向";
    if(c == "none") return "无";
    return compass;
}

std::string wind_scale_cn(int scale) {
    if(scale < 0) return "—";
    return std::to_string(scale) + "级";
}

uint32_t aqi_color(int aqi) {
    // 国标六档。色值挑的是明暗主题下都读得出来的中间调。
    if(aqi < 0) return 0x808080;
    if(aqi <= 50) return 0x35c759;    // 优
    if(aqi <= 100) return 0xd4b106;   // 良
    if(aqi <= 150) return 0xf59e0b;   // 轻度污染
    if(aqi <= 200) return 0xef4444;   // 中度污染
    if(aqi <= 300) return 0xa855f7;   // 重度污染
    return 0x991b1b;                  // 严重污染
}

const char *aqi_category_cn(int aqi) {
    if(aqi < 0) return "—";
    if(aqi <= 50) return "优";
    if(aqi <= 100) return "良";
    if(aqi <= 150) return "轻度污染";
    if(aqi <= 200) return "中度污染";
    if(aqi <= 300) return "重度污染";
    return "严重污染";
}

uint32_t warning_color(const std::string &color, const std::string &severity) {
    if(color == "blue") return 0x3b82f6;
    if(color == "yellow") return 0xeab308;
    if(color == "amber") return 0xf59e0b;
    if(color == "orange") return 0xf97316;
    if(color == "red") return 0xef4444;
    if(color == "black") return 0x6b7280;
    // 国外预警没有 colour code,退回按严重度分档。
    if(severity == "extreme") return 0x991b1b;
    if(severity == "severe") return 0xef4444;
    if(severity == "moderate") return 0xf59e0b;
    if(severity == "minor") return 0xeab308;
    return 0x6b7280;
}

// ISO8601:"2026-09-26T14:00+08:00" / "2026-09-26T14:00:00+08:00" / "2026-09-26"
std::string iso_hour(const std::string &iso) {
    const size_t t = iso.find('T');
    if(t == std::string::npos || iso.size() < t + 6) return iso;
    return iso.substr(t + 1, 5);   // "14:00"
}

std::string iso_hour_short(const std::string &iso) {
    const size_t t = iso.find('T');
    if(t == std::string::npos || iso.size() < t + 3) return iso;
    return iso.substr(t + 1, 2);   // "14"
}

std::string iso_date_md(const std::string &iso) {
    if(iso.size() < 10) return iso;
    return iso.substr(5, 5);       // "09-26"
}

std::string iso_date_ymd(const std::string &iso) {
    if(iso.size() < 10) return iso;
    return iso.substr(0, 10);
}

namespace {
// 把 "YYYY-MM-DD" 换成天数(tm 的 yday 不可比,直接转儒略式计数)。
long days_of(const std::string &ymd) {
    if(ymd.size() < 10) return 0;
    tm t{};
    t.tm_year = atoi(ymd.substr(0, 4).c_str()) - 1900;
    t.tm_mon = atoi(ymd.substr(5, 2).c_str()) - 1;
    t.tm_mday = atoi(ymd.substr(8, 2).c_str());
    t.tm_hour = 12;   // 正午,避开时区把它推到前一天
    return (long)(timegm(&t) / 86400);
}

int weekday_of(const std::string &ymd) {
    if(ymd.size() < 10) return 0;
    tm t{};
    t.tm_year = atoi(ymd.substr(0, 4).c_str()) - 1900;
    t.tm_mon = atoi(ymd.substr(5, 2).c_str()) - 1;
    t.tm_mday = atoi(ymd.substr(8, 2).c_str());
    t.tm_hour = 12;
    timegm(&t);
    return t.tm_wday;   // 0=周日
}
}  // namespace

std::string day_label(const std::string &iso, const std::string &today_iso) {
    const std::string ymd = iso_date_ymd(iso);
    const long d = days_of(ymd) - days_of(today_iso);
    if(d == 0) return "今天";
    if(d == 1) return "明天";
    if(d == 2) return "后天";
    static const char *wk[] = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};
    return wk[weekday_of(ymd) % 7];
}
