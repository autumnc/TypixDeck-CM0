#pragma once

#include <string>
#include <vector>

#include "cities.h"
#include "config.h"
#include "model.h"

// 和风天气客户端。接口分布(v1 是新 API Host 上的版本,v7 只有指数还在用):
//
//   实时天气   GET {host}/weather/v1/current/{lat}/{lon}
//   每日预报   GET {host}/weather/v1/daily/{lat}/{lon}?days=N
//   逐小时     GET {host}/weather/v1/hourly/{lat}/{lon}?hours=N
//   天气指数   GET {host}/v7/indices/1d?type=<ids>&location={lon},{lat}   ← 注意是「经,纬」
//   空气质量   GET {host}/airquality/v1/current/{lat}/{lon}
//   预警       GET {host}/weatheralert/v1/current/{lat}/{lon}
//   城市搜索   GET {host}/geo/v2/city/lookup?location=<关键词>
//
// 认证一律 Authorization: Bearer <JWT>,每次调用现签一个(签名是微秒级)。

// 一次取数的 6 份原始响应体。空串 = 那次请求没成功。
// 落缓存存的就是这个 —— 存原始体而不是解析结果,以后解析逻辑改了缓存自动跟着变,
// 不用维护一份「结构体 ↔ JSON」的双向映射。
struct QwRaw {
    std::string current, hourly, daily, air, indices, warning;
};

// 一次拉齐一个城市的所有数据。current 拿不到才算整体失败(返回 false);
// 逐小时/预报/指数/空气/预警任一失败只让对应那块留空,不影响别的。
// raw 非空时把原始响应体一并带出来(只有成功的那几份有内容)。
bool qw_fetch_all(const WeatherConfig &cfg, CityWeather &out, QwRaw *raw = nullptr);

// 只解析、不发请求:从缓存的原始响应体还原一份 CityWeather。给启动时读缓存用。
// current 缺失或解析不出来返回 false。fetched_at 是这份数据当初取到的时刻(UNIX 秒),
// 用来推 updatedAt 显示串。
bool qw_restore(const WeatherConfig &cfg, const QwRaw &raw, long long fetched_at,
                CityWeather &out);

// 按中文名/拼音/经纬度查城市。GeoAPI 返回的 lat/lon 直接喂给天气接口。
bool qw_geo_lookup(const WeatherConfig &cfg, const std::string &query,
                   std::vector<City> &out, std::string *err);

// 给 --selftest 用:签一个 JWT 打出来,并在只读接口上验一次认证。
// 返回是否认证通过。detail 里写诊断信息。
bool qw_auth_check(const WeatherConfig &cfg, std::string *detail);
