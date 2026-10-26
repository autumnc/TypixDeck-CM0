#include "qweather.h"

#include "http.h"
#include "icons.h"
#include "jwt.h"
#include "json_parser.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <thread>

namespace {

// 一次取数签一个 token 用到底(签名是微秒级,但没必要每个请求重签)。
// 有效期取 1 小时,远超一次取数的耗时,也远低于官方 24 小时上限。
constexpr int kTokenLifeSec = 3600;

// 主界面上要显示的生活指数。值是和风天气的 type ID,界面上显示的是接口返回的
// name,所以万一某个 ID 对不上,最多是少一行,不会显示错东西。
constexpr const char *kIndexTypes = "1,2,3,5,6,8,9,11,14,16";

// 一次取数并行发的接口数:实况 / 逐小时 / 每日 / 空气 / 指数 / 预警。
constexpr int kPartCount = 6;

struct Session {
    const WeatherConfig *cfg = nullptr;
    std::string pem;
    std::string token;
    std::string fatal;   // 非空 = 一个请求都还没发就失败了(配置/私钥问题)

    bool begin(const WeatherConfig &c) {
        cfg = &c;
        std::string why;
        if(!c.ready(&why)) {
            fatal = why;
            return false;
        }
        if(!jwt_load_key(c.key_file, &pem, &why)) {
            fatal = why;
            return false;
        }
        token = jwt_sign(pem, c.kid, c.developer_id, c.project_id, now_unix(),
                         kTokenLifeSec, &why);
        if(token.empty()) {
            fatal = "JWT 签名失败:" + why;
            return false;
        }
        return true;
    }

    // path 形如 "/weather/v1/current/24.87/118.68?lang=zh"。
    HttpResult get(const std::string &path) {
        HttpResult r;
        if(!fatal.empty()) {
            r.error = fatal;
            return r;
        }
        r = http_get(cfg->base_url() + path,
                     {"Authorization: Bearer " + token, "Accept-Encoding: gzip"});
        if(!r.ok) return r;
        // 和风天气用 HTTP 状态码表达认证/配额问题。v1 的响应体里没有 v7 那种
        // "code" 字段,所以状态码是主要判据。
        if(r.status == 401 || r.status == 403) {
            r.ok = false;
            r.error = "认证被拒(HTTP " + std::to_string(r.status) +
                      ")。检查 kid / project_id / developer_id 是否和控制台一致,"
                      "公钥是否已录入,以及设备时间是否准确。";
        } else if(r.status == 402) {
            r.ok = false;
            r.error = "超出配额(HTTP 402)";
        } else if(r.status == 404) {
            r.ok = false;
            r.error = "接口 404 —— API Host 或路径不对:" + path;
        } else if(r.status != 200) {
            r.ok = false;
            r.error = "HTTP " + std::to_string(r.status) + " " + path;
        }
        return r;
    }
};

// ---- JSON 取值小工具 -------------------------------------------------------
// 一律用 const JsonValue 接:非 const 的 operator[] 会往对象里塞一个空键,
// const 版才是在缺键时安静地返回空值。

double num_or(const JsonValue &v, double def) {
    if(v.isNumber()) return v.numberValue;
    if(v.isString()) {
        const char *s = v.stringValue.c_str();
        if(*s) return atof(s);
    }
    return def;
}

// 和风天气的湿度字段在 v1 里两种口径都出现过:实况给百分数(62),预报给 [0,1] 的
// 分数。按值判断比按接口判断稳 —— 湿度正好等于 1% 不现实。
double humidity_percent(const JsonValue &v) {
    if(!v.isNumber()) return -1;
    const double x = v.numberValue;
    return x <= 1.0 ? x * 100.0 : x;
}

struct Measure {
    double value = 0;
    std::string unit;
    bool ok = false;
};

Measure meas(const JsonValue &v) {
    Measure m;
    if(!v.isObject()) return m;
    if(!v.has("value")) return m;
    m.value = num_or(v["value"], 0);
    m.unit = v["unit"].asString();
    m.ok = true;
    return m;
}

// astro 里的日出日落:可能是字符串("05:42"),也可能是 {value:...} / {time:...}。
// 拿不准就给空串,界面显示 "—"。
std::string time_str(const JsonValue &v) {
    if(v.isString()) {
        std::string s = v.stringValue;
        // 万一给的是完整 ISO,只留 HH:MM。
        const size_t t = s.find('T');
        if(t != std::string::npos && s.size() >= t + 6) return s.substr(t + 1, 5);
        return s;
    }
    if(v.isObject()) {
        if(v.has("value")) return v["value"].asString();
        if(v.has("time")) return time_str(v["time"]);
    }
    return {};
}

std::string condition_text(const JsonValue &cond) {
    if(!cond.isObject()) return {};
    return cond["text"].asString();
}

int condition_code(const JsonValue &cond) {
    if(!cond.isObject()) return 999;
    const JsonValue &c = cond["code"];
    // 和风 v1 的现象码是字符串("501"),不是数字。早先按 asInt 读,它遇到字符串
    // 只会返回默认值,于是每个 code 都成 999 → 全屏图标变成 N/A。
    // 字符串和数字两种都收着,免得哪天接口换了类型又整片翻车。
    if(c.isString()) return atoi(c.asString().c_str());
    return c.asInt(999);
}

// ---- 各接口的解析 ----------------------------------------------------------

bool parse_current(const std::string &body, CurrentWeather &out, std::string *err) {
    const JsonValue j = JsonValue::parse(body);
    if(!j.isObject() || !j.has("temperature")) {
        if(err) *err = "实时天气响应里没有 temperature 字段";
        return false;
    }
    const Measure t = meas(j["temperature"]);
    out.temp = t.value;
    if(!t.unit.empty()) out.tempUnit = t.unit;

    const Measure fl = meas(j["feelsLike"]);
    out.feelsLike = fl.value;
    out.feelsUnit = fl.unit.empty() ? out.tempUnit : fl.unit;

    out.humidity = (int)std::lround(humidity_percent(j["humidity"]));   // -1 表示没有

    const JsonValue &cond = j["condition"];
    out.text = condition_text(cond);
    out.code = condition_code(cond);
    if(out.text.empty()) out.text = weather_text_cn(out.code);

    const JsonValue &wind = j["wind"];
    out.windDir = wind["direction"]["compass"].asString();
    const Measure ws = meas(wind["speed"]);
    out.windSpeed = ws.value;
    out.windSpeedUnit = ws.unit;
    out.windScale = wind["scale"].isNumber() ? wind["scale"].asInt(-1) : -1;

    const Measure pr = meas(j["pressure"]);
    out.pressure = pr.value;
    out.pressureUnit = pr.unit;

    const Measure vis = meas(j["visibility"]);
    out.visibility = vis.value;
    out.visibilityUnit = vis.unit;

    const Measure pa = meas(j["precipitation"]["amount"]);
    out.precip = pa.value;
    out.precipUnit = pa.unit;

    const Measure dp = meas(j["dewPoint"]);
    out.dewPoint = dp.value;
    out.dewUnit = dp.unit;

    // cloudCover / uvIndex 是裸数字;cloudCover 同样是 [0,1] 的分数。
    out.cloud = humidity_percent(j["cloudCover"]);
    out.uvIndex = j["uvIndex"].isNumber() ? j["uvIndex"].asNumber() : -1;

    out.obsTime = j["metadata"]["tag"].asString();   // 只作调试用
    out.valid = true;
    return true;
}

void parse_hourly(const std::string &body, std::vector<HourlyForecast> &out, int want) {
    const JsonValue j = JsonValue::parse(body);
    const JsonValue &arr = j["hours"];
    if(!arr.isArray()) return;
    for(size_t i = 0; i < arr.size() && (int)out.size() < want; ++i) {
        const JsonValue &h = arr[i];
        HourlyForecast f;
        f.time = h["forecastTime"].asString();
        f.text = condition_text(h["condition"]);
        f.code = condition_code(h["condition"]);
        f.temp = meas(h["temperature"]).value;
        const JsonValue &pop = h["precipitation"]["probability"];
        f.pop = pop.isNumber() ? pop.numberValue * 100.0 : -1;
        f.windDir = h["wind"]["direction"]["compass"].asString();
        f.windScale = h["wind"]["scale"].isNumber() ? h["wind"]["scale"].asInt(-1) : -1;
        out.push_back(f);
    }
}

void parse_daily(const std::string &body, std::vector<DailyForecast> &out, int want) {
    const JsonValue j = JsonValue::parse(body);
    const JsonValue &arr = j["days"];
    if(!arr.isArray()) return;
    for(size_t i = 0; i < arr.size() && (int)out.size() < want; ++i) {
        const JsonValue &d = arr[i];
        DailyForecast f;
        f.date = d["forecastStartTime"].asString();
        f.tempMax = meas(d["temperatureMax"]).value;
        f.tempMin = meas(d["temperatureMin"]).value;
        f.uv = d["uvIndexMax"].isNumber() ? d["uvIndexMax"].asNumber() : -1;

        // 白天/夜间各带一份 condition/humidity/wind/precipitation。
        const JsonValue &day = d["daytime"];
        const JsonValue &night = d["nighttime"];
        f.text = condition_text(day["condition"]);
        f.code = condition_code(day["condition"]);
        f.textNight = condition_text(night["condition"]);
        f.codeNight = condition_code(night["condition"]);
        if(f.text.empty()) f.text = f.textNight;
        if(f.text.empty()) f.text = weather_text_cn(f.code);

        f.humidity = humidity_percent(day["humidity"]);
        const JsonValue &pop = day["precipitation"]["probability"];
        f.pop = pop.isNumber() ? pop.numberValue * 100.0 : -1;
        f.windDir = day["wind"]["direction"]["compass"].asString();
        f.windScale = day["wind"]["scale"].isNumber() ? day["wind"]["scale"].asInt(-1) : -1;

        const JsonValue &astro = d["astro"];
        f.sunrise = time_str(astro["sunrise"]);
        f.sunset = time_str(astro["sunset"]);
        const JsonValue &mp = astro["moonPhase"];
        f.moonPhase = mp.isString() ? mp.stringValue : mp["value"].asString();

        out.push_back(f);
    }
}

void parse_air(const std::string &body, AirQuality &out) {
    const JsonValue j = JsonValue::parse(body);
    const JsonValue &idx = j["indexes"];
    if(!idx.isArray() || idx.size() == 0) return;

    // 优先中国标准(qaqi);没有就取第一条。
    const JsonValue *pick = &idx[(size_t)0];
    for(size_t i = 0; i < idx.size(); ++i) {
        if(idx[i]["code"].asString() == "qaqi") {
            pick = &idx[i];
            break;
        }
    }
    out.aqi = (int)std::lround(num_or((*pick)["aqi"], -1));
    out.aqiDisplay = (*pick)["aqiDisplay"].asString();
    out.category = (*pick)["category"].asString();
    out.primary = (*pick)["primaryPollutant"]["name"].asString();

    const JsonValue &pol = j["pollutants"];
    if(pol.isArray()) {
        for(size_t i = 0; i < pol.size(); ++i) {
            const std::string code = pol[i]["code"].asString();
            const double v = meas(pol[i]["concentration"]).value;
            if(code == "pm2p5") out.pm2p5 = v;
            else if(code == "pm10") out.pm10 = v;
            else if(code == "no2") out.no2 = v;
            else if(code == "so2") out.so2 = v;
            else if(code == "co") out.co = v;
            else if(code == "o3") out.o3 = v;
        }
    }
    out.valid = out.aqi >= 0;
}

void parse_indices(const std::string &body, std::vector<LifeIndex> &out) {
    const JsonValue j = JsonValue::parse(body);
    if(j["code"].asString() != "200") return;   // v7 才有 code 字段
    const JsonValue &arr = j["daily"];
    if(!arr.isArray()) return;
    for(size_t i = 0; i < arr.size(); ++i) {
        LifeIndex li;
        li.type = atoi(arr[i]["type"].asString().c_str());
        li.name = arr[i]["name"].asString();
        li.category = arr[i]["category"].asString();
        li.level = atoi(arr[i]["level"].asString().c_str());
        li.text = arr[i]["text"].asString();
        if(li.name.empty()) continue;
        out.push_back(li);
    }
}

void parse_warnings(const std::string &body, std::vector<WeatherWarning> &out) {
    const JsonValue j = JsonValue::parse(body);
    const JsonValue &arr = j["alerts"];
    if(!arr.isArray()) return;
    for(size_t i = 0; i < arr.size(); ++i) {
        const JsonValue &a = arr[i];
        // cancel 类型的预警只在一小时内有效,不该继续显示。
        if(a["messageType"]["code"].asString() == "cancel") continue;
        WeatherWarning w;
        w.id = a["id"].asString();
        w.title = a["headline"].asString();
        w.severity = a["severity"].asString();
        w.color = a["color"]["code"].asString();
        w.typeName = a["eventType"]["name"].asString();
        w.text = a["description"].asString();
        w.sender = a["senderName"].asString();
        w.pubTime = a["issuedTime"].asString();
        if(w.title.empty()) w.title = w.typeName;
        if(w.title.empty()) continue;
        out.push_back(w);
    }
}

// 把 6 份原始响应体解析成 CityWeather。current 解析不出来才返回 false,其余几块
// 各自独立、缺了就留空 —— 和联网取数是同一套语义,两条路共用这一段。
bool parse_all(const QwRaw &r, int hours, int days, CityWeather &out, std::string *err) {
    if(r.current.empty()) {
        if(err) *err = "实况响应为空";
        return false;
    }
    std::string e;
    if(!parse_current(r.current, out.current, &e)) {
        if(err) *err = e;
        return false;
    }

    out.hourly.clear();
    if(!r.hourly.empty()) parse_hourly(r.hourly, out.hourly, hours);

    out.daily.clear();
    if(!r.daily.empty()) parse_daily(r.daily, out.daily, days);

    out.air = AirQuality{};
    if(!r.air.empty()) parse_air(r.air, out.air);

    out.indices.clear();
    if(!r.indices.empty()) parse_indices(r.indices, out.indices);

    out.warnings.clear();
    if(!r.warning.empty()) parse_warnings(r.warning, out.warnings);

    return true;
}

// fetchedAt → 顶栏那行「18:32 更新」。跨天的把日期带上,免得昨天的数据看着像今天的。
std::string updated_at_text(long long when) {
    if(when <= 0) return {};
    const time_t t = (time_t)when;
    tm lt{};
    localtime_r(&t, &lt);
    const time_t n = time(nullptr);
    tm now{};
    localtime_r(&n, &now);
    char buf[32];
    if(lt.tm_year == now.tm_year && lt.tm_yday == now.tm_yday)
        snprintf(buf, sizeof buf, "%02d:%02d", lt.tm_hour, lt.tm_min);
    else
        snprintf(buf, sizeof buf, "%02d-%02d %02d:%02d", lt.tm_mon + 1, lt.tm_mday,
                 lt.tm_hour, lt.tm_min);
    return buf;
}

}  // namespace

bool qw_fetch_all(const WeatherConfig &cfg, CityWeather &out, QwRaw *raw) {
    Session s;
    if(!s.begin(cfg)) {
        out.error = s.fatal;
        return false;
    }

    const std::string lat = std::to_string(out.lat);
    const std::string lon = std::to_string(out.lon);
    const std::string loc = "/" + lat + "/" + lon;   // v1 天气接口的路径顺序是「纬/经」
    const std::string q = "?lang=" + cfg.lang + "&localTime=true";

    // 6 个接口一次全发出去。每个 get() 都会 fork 一个 curl 从头做 TLS 握手,顺序发就是
    // 6 次握手串起来(实测约 2 秒),并发发就只剩最长的那一次。
    // Session 在 begin() 之后只读、http_get 无状态,所以并发是安全的;但解析一律留到
    // join 之后单线程做 —— 不去赌 JSON 解析器可重入。
    const std::string paths[kPartCount] = {
        "/weather/v1/current" + loc + q,
        "/weather/v1/hourly" + loc + q + "&hours=" + std::to_string(cfg.hours),
        "/weather/v1/daily" + loc + q + "&days=" + std::to_string(cfg.days),
        "/airquality/v1/current" + loc + "?lang=" + cfg.lang,
        // 指数还在 v7 上,而且 location 是「经度,纬度」——和上面几个的路径顺序相反。
        "/v7/indices/1d?type=" + std::string(kIndexTypes) + "&location=" + lon + "," +
            lat + "&lang=" + cfg.lang,
        "/weatheralert/v1/current" + loc + q,
    };

    HttpResult res[kPartCount];
    {
        std::thread th[kPartCount];
        for(int i = 0; i < kPartCount; ++i)
            th[i] = std::thread([&s, &res, &paths, i] { res[i] = s.get(paths[i]); });
        for(int i = 0; i < kPartCount; ++i) th[i].join();
    }

    // ok 的才有 body;没成的留空串 —— 空串就是「这块没有」的判据。
    QwRaw r;
    if(res[0].ok) r.current = res[0].body;
    if(res[1].ok) r.hourly = res[1].body;
    if(res[2].ok) r.daily = res[2].body;
    if(res[3].ok) r.air = res[3].body;
    if(res[4].ok) r.indices = res[4].body;
    if(res[5].ok) r.warning = res[5].body;

    // 实况拿不到才算整体失败,错误信息取实况那条。
    if(!res[0].ok) {
        out.error = res[0].error;
        out.current.valid = false;
        return false;
    }

    std::string err;
    if(!parse_all(r, cfg.hours, cfg.days, out, &err)) {
        out.error = err;
        return false;
    }
    if(raw) *raw = r;

    out.fetchedAt = now_unix();
    out.updatedAt = updated_at_text(out.fetchedAt);
    out.fetched = true;
    out.error.clear();
    return true;
}

bool qw_restore(const WeatherConfig &cfg, const QwRaw &raw, long long fetched_at,
                CityWeather &out) {
    std::string err;
    if(!parse_all(raw, cfg.hours, cfg.days, out, &err)) {
        out.error = err;
        return false;
    }
    out.fetchedAt = fetched_at;
    out.updatedAt = updated_at_text(fetched_at);
    out.fetched = true;
    out.error.clear();
    return true;
}

bool qw_geo_lookup(const WeatherConfig &cfg, const std::string &query,
                   std::vector<City> &out, std::string *err) {
    Session s;
    if(!s.begin(cfg)) {
        if(err) *err = s.fatal;
        return false;
    }
    // location 里可能有空格/逗号/中文,按字节做百分号转义。
    // UTF-8 的每个字节都得转 —— 原样发出去和风会直接拒(400)。
    std::string esc;
    for(char c : query) {
        const unsigned char u = (unsigned char)c;
        if(u == ' ' || u == ',' || u == '&' || u == '?' || u == '#' || u >= 0x80) {
            char b[4];
            snprintf(b, sizeof b, "%%%02X", u);
            esc += b;
        } else {
            esc += c;
        }
    }
    const HttpResult r = s.get("/geo/v2/city/lookup?location=" + esc +
                               "&number=10&lang=" + cfg.lang);
    if(!r.ok) {
        if(err) *err = r.error;
        return false;
    }
    const JsonValue j = JsonValue::parse(r.body);
    if(j["code"].asString() != "200") {
        if(err) *err = "城市查询返回 code=" + j["code"].asString();
        return false;
    }
    const JsonValue &arr = j["location"];
    if(!arr.isArray()) {
        if(err) *err = "城市查询没有结果";
        return false;
    }
    for(size_t i = 0; i < arr.size(); ++i) {
        City c;
        // 名字带上上级行政区,免得「朝阳」这种重名分不清是哪儿。
        const std::string name = arr[i]["name"].asString();
        const std::string adm2 = arr[i]["adm2"].asString();
        const std::string adm1 = arr[i]["adm1"].asString();
        c.name = name;
        if(!adm2.empty() && adm2 != name) c.name += "·" + adm2;
        if(!adm1.empty() && adm1 != adm2) c.name += " " + adm1;
        c.lat = atof(arr[i]["lat"].asString().c_str());
        c.lon = atof(arr[i]["lon"].asString().c_str());
        if(name.empty() || (c.lat == 0 && c.lon == 0)) continue;
        out.push_back(c);
    }
    if(out.empty()) {
        if(err) *err = "没找到匹配的城市";
        return false;
    }
    return true;
}

bool qw_auth_check(const WeatherConfig &cfg, std::string *detail) {
    Session s;
    if(!s.begin(cfg)) {
        if(detail) *detail = s.fatal;
        return false;
    }
    if(detail) {
        char buf[64];
        snprintf(buf, sizeof buf, "token 长度 %zu,前 32 字符 %s…",
                 s.token.size(), s.token.substr(0, 32).c_str());
        *detail = buf;
    }
    // geo 是最便宜的只读接口,用它验认证刚好。
    const HttpResult r = s.get("/geo/v2/city/lookup?location=beijing&number=1&lang=zh");
    if(!r.ok) {
        if(detail) *detail += "\n  认证自检失败:" + r.error;
        return false;
    }
    const JsonValue j = JsonValue::parse(r.body);
    const bool ok = j["code"].asString() == "200";
    if(detail) {
        *detail += ok ? "\n  认证通过(GeoAPI 返回 200)"
                      : "\n  GeoAPI 返回 code=" + j["code"].asString();
    }
    return ok;
}
