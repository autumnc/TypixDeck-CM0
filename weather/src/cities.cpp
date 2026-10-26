#include "cities.h"

#include "config.h"
#include "settings.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>
#include <unistd.h>

namespace {

// 内置常用城市:中文名 / 全拼 / 纬度 / 经度。
// 经纬度是各市市政府所在地的近似坐标(和风天气的 GeoAPI 允许直接吃经纬度,
// 所以不必先查 LocationID;差个几百米对天气预报没影响)。
const BuiltinCity kBuiltin[] = {
    {"北京", "beijing", 39.9042, 116.4074},
    {"上海", "shanghai", 31.2304, 121.4737},
    {"广州", "guangzhou", 23.1291, 113.2644},
    {"深圳", "shenzhen", 22.5431, 114.0579},
    {"天津", "tianjin", 39.0842, 117.2009},
    {"重庆", "chongqing", 29.5630, 106.5516},
    {"成都", "chengdu", 30.5728, 104.0668},
    {"杭州", "hangzhou", 30.2741, 120.1551},
    {"南京", "nanjing", 32.0603, 118.7969},
    {"武汉", "wuhan", 30.5928, 114.3055},
    {"西安", "xian", 34.3416, 108.9398},
    {"苏州", "suzhou", 31.2989, 120.5853},
    {"郑州", "zhengzhou", 34.7466, 113.6254},
    {"长沙", "changsha", 28.2282, 112.9388},
    {"东莞", "dongguan", 23.0207, 113.7518},
    {"沈阳", "shenyang", 41.8057, 123.4315},
    {"青岛", "qingdao", 36.0671, 120.3826},
    {"合肥", "hefei", 31.8206, 117.2272},
    {"佛山", "foshan", 23.0219, 113.1214},
    {"宁波", "ningbo", 29.8683, 121.5440},
    {"昆明", "kunming", 24.8801, 102.8329},
    {"无锡", "wuxi", 31.4912, 120.3119},
    {"济南", "jinan", 36.6512, 117.1201},
    {"大连", "dalian", 38.9140, 121.6147},
    {"福州", "fuzhou", 26.0745, 119.2965},
    {"厦门", "xiamen", 24.4798, 118.0894},
    {"哈尔滨", "haerbin", 45.8038, 126.5349},
    {"温州", "wenzhou", 27.9938, 120.6994},
    {"南宁", "nanning", 22.8170, 108.3665},
    {"长春", "changchun", 43.8171, 125.3235},
    {"泉州", "quanzhou", 24.8741, 118.6757},
    {"石家庄", "shijiazhuang", 38.0428, 114.5149},
    {"贵阳", "guiyang", 26.6470, 106.6302},
    {"南昌", "nanchang", 28.6820, 115.8579},
    {"金华", "jinhua", 29.0784, 119.6474},
    {"常州", "changzhou", 31.8107, 119.9740},
    {"南通", "nantong", 31.9802, 120.8943},
    {"嘉兴", "jiaxing", 30.7522, 120.7551},
    {"太原", "taiyuan", 37.8706, 112.5489},
    {"徐州", "xuzhou", 34.2618, 117.1859},
    {"乌鲁木齐", "wulumuqi", 43.8256, 87.6168},
    {"兰州", "lanzhou", 36.0611, 103.8343},
    {"呼和浩特", "huhehaote", 40.8414, 111.7519},
    {"银川", "yinchuan", 38.4872, 106.2309},
    {"西宁", "xining", 36.6171, 101.7782},
    {"拉萨", "lasa", 29.6520, 91.1721},
    {"海口", "haikou", 20.0444, 110.1999},
    {"三亚", "sanya", 18.2528, 109.5119},
    {"珠海", "zhuhai", 22.2710, 113.5767},
    {"中山", "zhongshan", 22.5176, 113.3928},
    {"惠州", "huizhou", 23.1115, 114.4161},
    {"汕头", "shantou", 23.3535, 116.6820},
    {"桂林", "guilin", 25.2736, 110.2900},
    {"洛阳", "luoyang", 34.6197, 112.4540},
    {"烟台", "yantai", 37.4638, 121.4479},
    {"潍坊", "weifang", 36.7069, 119.1618},
    {"绍兴", "shaoxing", 30.0303, 120.5802},
    {"台州", "taizhou", 28.6564, 121.4207},
    {"香港", "xianggang", 22.3193, 114.1694},
    {"澳门", "aomen", 22.1987, 113.5439},
    {"台北", "taibei", 25.0330, 121.5654},
};

std::string trim(const std::string &s) {
    size_t b = 0, e = s.size();
    while(b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    while(e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return s.substr(b, e - b);
}

}  // namespace

const std::vector<BuiltinCity> &builtin_cities() {
    static const std::vector<BuiltinCity> table(std::begin(kBuiltin), std::end(kBuiltin));
    return table;
}

std::string cities_path() { return weather_data_dir() + "/cities.tsv"; }

std::vector<City> cities_load() {
    std::vector<City> out;
    FILE *f = fopen(cities_path().c_str(), "rb");
    if(f) {
        char line[512];
        while(fgets(line, sizeof line, f)) {
            std::string s = trim(line);
            if(s.empty() || s[0] == '#') continue;
            // 名称 \t 纬度 \t 经度
            const size_t t1 = s.find('\t');
            if(t1 == std::string::npos) continue;
            const size_t t2 = s.find('\t', t1 + 1);
            if(t2 == std::string::npos) continue;
            City c;
            c.name = trim(s.substr(0, t1));
            c.lat = atof(s.substr(t1 + 1, t2 - t1 - 1).c_str());
            c.lon = atof(s.substr(t2 + 1).c_str());
            if(c.name.empty()) continue;
            out.push_back(c);
        }
        fclose(f);
    }
    if(out.empty()) {
        // 首次运行:默认泉州(用户 2026-09-26 指定)。
        out.push_back(City{"泉州", 24.8741, 118.6757});
    }
    return out;
}

bool cities_save(const std::vector<City> &cities) {
    const std::string path = cities_path();
    const std::string tmp = path + ".tmp";
    FILE *f = fopen(tmp.c_str(), "wb");
    if(!f) return false;
    fprintf(f, "# 城市列表:名称\\t纬度\\t经度。第一行是启动时默认显示的城市。\n");
    fprintf(f, "# 这个文件由「天气」自己维护,也可以手工编辑。\n");
    for(const City &c : cities) {
        fprintf(f, "%s\t%.4f\t%.4f\n", c.name.c_str(), c.lat, c.lon);
    }
    const bool ok = fflush(f) == 0 && !ferror(f);
    fclose(f);
    if(!ok) {
        unlink(tmp.c_str());
        return false;
    }
    return rename(tmp.c_str(), path.c_str()) == 0;
}

std::vector<City> builtin_match(const std::string &prefix, int limit) {
    std::vector<City> out;
    if(prefix.empty()) {
        for(const BuiltinCity &b : builtin_cities()) {
            if((int)out.size() >= limit) break;
            out.push_back(City{b.name, b.lat, b.lon});
        }
        return out;
    }
    std::string lower;
    lower.reserve(prefix.size());
    for(unsigned char c : prefix) lower += (char)tolower(c);

    for(const BuiltinCity &b : builtin_cities()) {
        if((int)out.size() >= limit) break;
        // 中文前缀,或拼音前缀(让「quan」也能命中「泉州」)。
        const bool name_hit = strncmp(b.name, prefix.c_str(), strlen(prefix.c_str())) == 0;
        const bool py_hit = strncmp(b.pinyin, lower.c_str(), lower.size()) == 0;
        if(name_hit || py_hit) out.push_back(City{b.name, b.lat, b.lon});
    }
    return out;
}
