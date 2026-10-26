#pragma once

#include <string>

// ~/.typix-weather/config,一行一个 key=value。
// 认证走 JWT(Ed25519),不走 API KEY —— 用户 2026-09-26 指定。
struct WeatherConfig {
    std::string api_host;        // 形如 abcxyz.qweatherapi.com(控制台「设置」页)
    std::string key_file;        // Ed25519 私钥 PEM 的路径
    std::string kid;             // 凭据 ID(控制台「项目管理」里那条 JWT 凭据)
    std::string project_id;      // 项目 ID(sub)
    std::string developer_id;    // 开发者 ID, Q 开头 10 位(iss)
    std::string lang = "zh";     // 语言
    int refresh_minutes = 15;    // 自动刷新间隔;0 = 不自动刷新
    int hours = 24;              // 逐小时条取多少小时(1–240)
    int days = 7;                // 未来预报天数(1–10)

    // 认证五件套齐了没有;不齐时 why 里写清楚缺哪个。
    bool ready(std::string *why = nullptr) const;
    // "https://<api_host>";api_host 已经带了 scheme 就不再补。
    std::string base_url() const;
};

std::string weather_data_dir();      // ~/.typix-weather
std::string config_path();           // ~/.typix-weather/config

bool config_load(WeatherConfig &out);
bool config_save(const WeatherConfig &cfg);

// 认证五件套还没填时,给一份带注释的模板落盘,用户照着填。
void config_write_template();
