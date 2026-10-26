#include "config.h"

#include "settings.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {

std::string trim(const std::string &s) {
    size_t b = 0, e = s.size();
    while(b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    while(e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return s.substr(b, e - b);
}

}  // namespace

std::string weather_data_dir() {
    const std::string dir = home_dir() + "/.typix-weather";
    mkdir(dir.c_str(), 0755);   // 已存在时返回 EEXIST,不管
    return dir;
}

std::string config_path() { return weather_data_dir() + "/config"; }

bool WeatherConfig::ready(std::string *why) const {
    const char *missing = nullptr;
    if(api_host.empty()) missing = "api_host(控制台「设置」里的 API Host)";
    else if(kid.empty()) missing = "kid(凭据 ID)";
    else if(project_id.empty()) missing = "project_id(项目 ID)";
    else if(developer_id.empty()) missing = "developer_id(开发者 ID,Q 开头)";
    else if(key_file.empty()) missing = "key_file(Ed25519 私钥路径)";
    if(missing) {
        if(why) *why = std::string("配置缺 ") + missing + ",见 " + config_path();
        return false;
    }
    return true;
}

std::string WeatherConfig::base_url() const {
    // 尾斜杠先吃掉:否则和后面的 "/weather/v1/..." 拼出 "//",和风会当路径不对。
    std::string h = api_host;
    while(!h.empty() && h.back() == '/') h.pop_back();
    if(h.rfind("http://", 0) == 0 || h.rfind("https://", 0) == 0)
        return h;
    return "https://" + h;
}

bool config_load(WeatherConfig &out) {
    FILE *f = fopen(config_path().c_str(), "rb");
    if(!f) return false;
    char line[1024];
    while(fgets(line, sizeof line, f)) {
        std::string s = trim(line);
        if(s.empty() || s[0] == '#') continue;
        const size_t eq = s.find('=');
        if(eq == std::string::npos) continue;
        const std::string k = trim(s.substr(0, eq));
        const std::string v = trim(s.substr(eq + 1));

        if(k == "api_host") out.api_host = v;
        else if(k == "key_file") out.key_file = v;
        else if(k == "kid") out.kid = v;
        else if(k == "project_id") out.project_id = v;
        else if(k == "developer_id") out.developer_id = v;
        else if(k == "lang") out.lang = v.empty() ? "zh" : v;
        else if(k == "refresh_minutes") out.refresh_minutes = atoi(v.c_str());
        else if(k == "hours") out.hours = atoi(v.c_str());
        else if(k == "days") out.days = atoi(v.c_str());
    }
    fclose(f);

    // 边界夹一下:接口自己的上限是 240 小时 / 10 天,指数最多 3 天。
    if(out.hours < 1 || out.hours > 240) out.hours = 24;
    if(out.days < 1 || out.days > 10) out.days = 7;
    if(out.refresh_minutes < 0) out.refresh_minutes = 15;
    // key_file 留空时给个默认位置,省得用户在模板里再抄一遍自己的家目录。
    if(out.key_file.empty()) out.key_file = weather_data_dir() + "/ed25519-private.pem";
    return true;
}

bool config_save(const WeatherConfig &cfg) {
    const std::string path = config_path();
    const std::string tmp = path + ".tmp";
    FILE *f = fopen(tmp.c_str(), "wb");
    if(!f) return false;
    fprintf(f, "# 「天气」配置 —— 和风天气(dev.qweather.com)\n");
    fprintf(f, "# 认证方式:JSON Web Token(Ed25519)。私钥在 key_file 指向的文件里,\n");
    fprintf(f, "# 公钥要贴到控制台「项目管理 → 凭据」里验签。\n");
    fprintf(f, "api_host=%s\n", cfg.api_host.c_str());
    fprintf(f, "key_file=%s\n", cfg.key_file.c_str());
    fprintf(f, "kid=%s\n", cfg.kid.c_str());
    fprintf(f, "project_id=%s\n", cfg.project_id.c_str());
    fprintf(f, "developer_id=%s\n", cfg.developer_id.c_str());
    fprintf(f, "lang=%s\n", cfg.lang.c_str());
    fprintf(f, "refresh_minutes=%d\n", cfg.refresh_minutes);
    fprintf(f, "hours=%d\n", cfg.hours);
    fprintf(f, "days=%d\n", cfg.days);
    const bool ok = fflush(f) == 0 && !ferror(f);
    fclose(f);
    if(!ok) {
        unlink(tmp.c_str());
        return false;
    }
    return rename(tmp.c_str(), path.c_str()) == 0;
}

void config_write_template() {
    // 已经有一份就不覆盖 —— 里面可能填着用户的真凭据。
    FILE *probe = fopen(config_path().c_str(), "rb");
    if(probe) {
        fclose(probe);
        return;
    }
    WeatherConfig cfg;
    cfg.key_file = weather_data_dir() + "/ed25519-private.pem";
    config_save(cfg);
}
