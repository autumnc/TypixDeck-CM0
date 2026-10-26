#pragma once

#include "http.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace bili {

using Json = nlohmann::json;
using Params = std::map<std::string, std::string>;

// 数据目录 ~/.typix-bilibili(和 ~/.typix-weather / ~/.typix-dict 一个惯例)。
std::string data_dir();
// 登录凭据的 cookie jar,curl 自己读写。只有 API / Passport 请求带它,
// 封面和 CDN 请求一律不带。
std::string cookie_jar_path();

// 去掉 HTML 标签和实体,再按 limit 个字节截断(不会切断 UTF-8 序列)。
std::string clean(const std::string &text, size_t limit = 512);
// 从任意文本里挑出第一个 BV 号;没有返回空串。
std::string video_id(const std::string &input);
// 只放行 B 站自己的 CDN 域名,且 URL 结构合法。
bool media_url(const std::string &url);
// WBI:mixin_key 的换位表,以及带签名的查询串。
std::string mixin(const std::string &image, const std::string &sub);
std::string sign(const Params &params, const std::string &key, int64_t timestamp);
// 把一个视频对象(热门/搜索/详情的元素)压成界面要的那几个字段。
Json summary(const Json &video);

struct Stream {
    std::string url;
    int duration = 0;
    int quality = 16;
};

// 一次 HTTP 往返。with_cookies 为真才允许带登录凭据 —— 封面 / CDN 那条路必须传 false。
using Transport = std::function<HttpResponse(const std::string &url,
                                             const std::vector<std::string> &headers,
                                             bool with_cookies)>;

class Api {
public:
    explicit Api(Transport transport = {});

    Json popular(int page);
    Json portrait(int page);
    Json search(const std::string &query, int page);
    Json detail(const std::string &bvid);
    Stream stream(const std::string &bvid, int64_t cid);
    Json account();
    Json qr();
    Json poll(const std::string &key);
    // 封面落 ~/.typix-bilibili/posters/<bvid>.png;已有就直接返回,最多留 60 张。
    // 取不到或格式不对返回空串(界面按「没有封面」处理)。
    std::string poster(const Json &video);
    // 删掉 cookie jar = 退出登录。
    void logout();

private:
    Json request(const std::string &path, Params params = {}, bool signed_request = false,
                 bool passport = false, bool raw = false);

    Transport transport_;
    std::string key_;
    int64_t key_time_ = 0;
};

}  // namespace bili
