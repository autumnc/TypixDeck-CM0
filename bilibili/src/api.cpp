// B 站接口层。流程和 WBI 换位表取自 C1Max-Apps 的 bilibili(其本身改编自 wiliwili),
// 运输层换成 curl 子进程,摘要换成 OpenSSL。
#include "api.h"

#include <openssl/evp.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <regex>
#include <set>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

namespace bili {

namespace {

const char *kUserAgent = "User-Agent: Mozilla/5.0";
const char *kReferer = "Referer: https://www.bilibili.com/";

std::string home_lite() {
    const char *p = getenv("HOME");
    return (p && *p) ? std::string(p) : std::string("/tmp");
}

// POSTER: 从 JSON 里取字段的小工具,类型不对一律回落到默认值。
std::string str(const Json &j, const char *k, const std::string &fallback = "") {
    return j.contains(k) && j[k].is_string() ? j[k].get<std::string>() : fallback;
}

int64_t number(const Json &j, const char *k, int64_t fallback = 0) {
    return j.contains(k) && j[k].is_number_integer() ? j[k].get<int64_t>() : fallback;
}

void md5_hex(const std::string &input, char out[33]) {
    unsigned char digest[16];
    unsigned int len = sizeof digest;
    if(EVP_Digest(input.data(), input.size(), digest, &len, EVP_md5(), nullptr) != 1)
        throw std::runtime_error("签名计算失败");
    static const char *hex = "0123456789abcdef";
    for(int i = 0; i < 16; i++) {
        out[i * 2] = hex[digest[i] >> 4];
        out[i * 2 + 1] = hex[digest[i] & 15];
    }
    out[32] = 0;
}

// 原子落盘(mkstemp + fsync + rename)。api.cpp 要能单编进主机回归,
// 所以不借 safe_file.cpp,这几行自己带着。
bool write_atomic(const std::string &path, const std::string &body) {
    std::string tmpl = path + ".XXXXXX";
    std::vector<char> name(tmpl.begin(), tmpl.end());
    name.push_back(0);
    const int fd = mkstemp(name.data());
    if(fd < 0) return false;
    size_t off = 0;
    while(off < body.size()) {
        const ssize_t w = write(fd, body.data() + off, body.size() - off);
        if(w <= 0) { close(fd); unlink(name.data()); return false; }
        off += size_t(w);
    }
    fsync(fd);
    close(fd);
    if(rename(name.data(), path.c_str()) != 0) { unlink(name.data()); return false; }
    return true;
}

}  // namespace

std::string data_dir() {
    static const std::string dir = home_lite() + "/.typix-bilibili";
    return dir;
}

std::string cookie_jar_path() {
    static const std::string jar = data_dir() + "/cookies.txt";
    return jar;
}

std::string clean(const std::string &s, size_t limit) {
    std::string out;
    bool tag = false;
    for(unsigned char c : s) {
        if(c == '<') { tag = true; continue; }
        if(c == '>') { tag = false; continue; }
        if(!tag && (c >= 32 || c == '\n')) out += char(c);
    }
    for(const auto &pair : std::vector<std::pair<std::string, std::string>>{
            {"&amp;", "&"}, {"&quot;", "\""}, {"&#39;", "'"},
            {"&lt;", "<"}, {"&gt;", ">"}, {"&nbsp;", " "}}) {
        size_t p = 0;
        while((p = out.find(pair.first, p)) != std::string::npos) {
            out.replace(p, pair.first.size(), pair.second);
            p += pair.second.size();
        }
    }
    if(out.size() > limit) {
        size_t n = limit;
        while(n && (static_cast<unsigned char>(out[n]) & 0xc0) == 0x80) --n;
        out.resize(n);
    }
    return out;
}

std::string video_id(const std::string &s) {
    std::smatch m;
    return std::regex_search(s, m, std::regex("BV[0-9A-Za-z]{10}(?![0-9A-Za-z])")) ? m.str() : "";
}

bool media_url(const std::string &u) {
    try {
        auto origin = url_origin(u);
        auto host = origin.substr(origin.find("://") + 3);
        if(u.size() > 8192 || u.find_first_of("\\\r\n\t ") != std::string::npos) return false;
        for(const std::string &suffix : {".bilivideo.com", ".bilivideo.cn", ".hdslb.com", ".bilibili.com"})
            if(host.size() > suffix.size() &&
               host.compare(host.size() - suffix.size(), suffix.size(), suffix) == 0)
                return true;
    } catch(...) {}
    return false;
}

std::string mixin(const std::string &image, const std::string &sub) {
    static const int order[] = {46, 47, 18, 2, 53, 8, 23, 32, 15, 50, 10, 31, 58, 3, 45, 35,
                                27, 43, 5, 49, 33, 9, 42, 19, 29, 28, 14, 39, 12, 38, 41, 13};
    auto key = [](const std::string &u) {
        const auto at = u.rfind('/');
        const auto part = u.substr(at == std::string::npos ? 0 : at + 1);
        return part.substr(0, part.find('.'));
    };
    const std::string raw = key(image) + key(sub);
    if(raw.size() != 64) throw std::runtime_error("B 站签名响应无效");
    std::string out;
    for(int n : order) out += raw[n];
    return out;
}

std::string sign(const Params &params, const std::string &key, int64_t timestamp) {
    Params p = params;
    p.erase("w_rid");
    p["wts"] = std::to_string(timestamp);
    std::string query;
    for(auto &kv : p) {
        auto v = kv.second;
        v.erase(std::remove_if(v.begin(), v.end(), [](char c) {
                    return std::string("!'()*").find(c) != std::string::npos;
                }), v.end());
        if(!query.empty()) query += '&';
        query += url_encode(kv.first) + "=" + url_encode(v);
    }
    char hex[33];
    md5_hex(query + key, hex);
    return query + "&w_rid=" + hex;
}

Json summary(const Json &v) {
    auto id = video_id(str(v, "bvid"));
    if(id.empty()) throw std::runtime_error("视频缺少 BV 号");
    auto owner = v.value("owner", Json::object());
    int64_t duration = number(v, "duration");
    if(!duration && v.contains("duration") && v["duration"].is_string()) {
        const std::string d = v["duration"];
        std::smatch m;
        if(std::regex_match(d, m, std::regex("([0-9]{1,4}):([0-9]{2})")))
            duration = std::stoi(m[1]) * 60 + std::stoi(m[2]);
    }
    auto dim = v.value("dimension", Json::object());
    if(!dim.is_object()) dim = Json::object();
    auto width = number(dim, "width", number(v, "width")), height = number(dim, "height", number(v, "height"));
    const auto rotation = (number(dim, "rotate") % 360 + 360) % 360;
    if(rotation == 90 || rotation == 270) std::swap(width, height);
    if(width <= 0 || height <= 0 || width > 32768 || height > 32768) width = height = 0;
    return {{"bvid", id},
            {"title", clean(str(v, "title", "未命名视频"), 256)},
            {"author", clean(str(owner, "name", str(v, "author")), 128)},
            {"pic", str(v, "pic")},
            {"duration", std::clamp<int64_t>(duration, 0, 86400)},
            {"cid", number(v, "cid")},
            {"width", width},
            {"height", height}};
}

Api::Api(Transport transport) : transport_(std::move(transport)) {
    if(!transport_)
        transport_ = [](const std::string &u, const std::vector<std::string> &h, bool cookies) {
            return curl_request(u, h, std::string(), cookies ? cookie_jar_path() : std::string());
        };
}

Json Api::request(const std::string &path, Params params, bool signed_request, bool passport, bool raw) {
    std::string query;
    if(signed_request) {
        const auto now = std::time(nullptr);
        if(key_.empty() || now - key_time_ > 3600) {
            // 拿 wbi_img 这一步本身不带签名,但要走同一个 cookie jar —— 没登录也能拿到。
            auto nav = request("/x/web-interface/nav", {}, false, false, true);
            auto w = nav.at("data").at("wbi_img");
            key_ = mixin(w.at("img_url"), w.at("sub_url"));
            key_time_ = now;
        }
        query = sign(params, key_, now);
    } else {
        for(const auto &kv : params) {
            if(!query.empty()) query += '&';
            query += url_encode(kv.first) + "=" + url_encode(kv.second);
        }
    }
    const std::vector<std::string> h = {kUserAgent, kReferer, "Accept: application/json"};
    const std::string url = (passport ? "https://passport.bilibili.com" : "https://api.bilibili.com") +
                            path + (query.empty() ? "" : "?" + query);
    auto r = transport_(url, h, true);
    if(r.status != 200)
        throw std::runtime_error(r.error.empty()
                                     ? "B 站 HTTP " + std::to_string(r.status) + ",请稍后重试"
                                     : r.error);
    auto j = Json::parse(r.body);
    if(!j.is_object()) throw std::runtime_error("B 站响应无效");
    const auto code = number(j, "code", -999);
    if(code != 0 && !raw)
        throw std::runtime_error("B 站 " + std::to_string(code) + " · " + clean(str(j, "message", "请求失败"), 160));
    return raw ? j : j.value("data", Json::object());
}

Json Api::popular(int page) {
    auto d = request("/x/web-interface/popular",
                     {{"pn", std::to_string(std::clamp(page, 1, 100))}, {"ps", "20"}});
    Json list = Json::array();
    for(auto &v : d.at("list")) {
        try { list.push_back(summary(v)); } catch(...) {}
        if(list.size() == 20) break;
    }
    return {{"items", list}, {"more", page < 100 && !d.value("no_more", false)}};
}

Json Api::portrait(int page) {
    // 公开热门结果的一个本地筛选,不是某个没公开的手机推荐流。尺寸未知或方形的都不算竖屏。
    Json list = Json::array();
    std::set<std::string> seen;
    bool more = false;
    if(page < 1 || page > 34) return {{"items", list}, {"more", false}};
    for(int n = (page - 1) * 3 + 1; n <= std::min(page * 3, 100); ++n) {
        auto batch = popular(n);
        for(auto &v : batch["items"])
            if(v.value("width", 0) > 0 && v.value("height", 0) > v.value("width", 0) &&
               seen.insert(v["bvid"]).second)
                list.push_back(v);
        more = batch.value("more", false);
        if(!more) break;
    }
    return {{"items", list}, {"more", more}};
}

Json Api::search(const std::string &q, int page) {
    if(q.empty() || q.size() > 160) throw std::runtime_error("请输入关键词或 BV 号");
    const auto id = video_id(q);
    if(!id.empty()) return {{"items", Json::array({summary(detail(id))})}, {"more", false}};
    auto d = request("/x/web-interface/wbi/search/type",
                     {{"keyword", q},
                      {"search_type", "video"},
                      {"page", std::to_string(std::clamp(page, 1, 100))},
                      {"page_size", "20"},
                      {"order", "totalrank"}},
                     true);
    Json list = Json::array();
    if(d.contains("result"))
        for(auto &v : d["result"]) {
            try { list.push_back(summary(v)); } catch(...) {}
            if(list.size() == 20) break;
        }
    return {{"items", list}, {"more", page < number(d, "numPages")}};
}

Json Api::detail(const std::string &input) {
    const auto id = video_id(input);
    if(id.empty()) throw std::runtime_error("BV 号格式无效");
    auto d = request("/x/web-interface/view", {{"bvid", id}});
    auto out = summary(d);
    out["owner"] = {{"name", out["author"]}};
    out["desc"] = clean(str(d, "desc"), 1024);
    out["pages"] = Json::array();
    for(auto &p : d.at("pages")) {
        const auto cid = number(p, "cid");
        if(cid > 0)
            out["pages"].push_back({{"cid", cid},
                                    {"part", clean(str(p, "part", "正片"), 160)},
                                    {"duration", number(p, "duration")}});
        if(out["pages"].size() == 256) break;
    }
    if(out["pages"].empty()) throw std::runtime_error("没有可播放的分 P");
    return out;
}

Stream Api::stream(const std::string &id, int64_t cid) {
    if(video_id(id) != id || cid <= 0) throw std::runtime_error("视频参数无效");
    auto d = request("/x/player/wbi/playurl",
                     {{"bvid", id},
                      {"cid", std::to_string(cid)},
                      {"qn", "16"},
                      {"fnval", "1"},
                      {"fnver", "0"},
                      {"fourk", "0"},
                      {"platform", "html5"}},
                     true);
    if(!d.contains("durl") || !d["durl"].is_array() || d["durl"].size() != 1)
        throw std::runtime_error("此视频没有单文件 MP4 直播放源");
    auto u = str(d["durl"][0], "url");
    if(!media_url(u)) throw std::runtime_error("视频源地址无效");
    if(number(d, "quality", 999) > 16) throw std::runtime_error("服务器没有返回 360p 低清视频");
    return {u, int(number(d, "timelength") / 1000), int(number(d, "quality", 16))};
}

Json Api::account() {
    auto j = request("/x/web-interface/nav", {}, false, false, true);
    auto d = j.value("data", Json::object());
    return {{"logged_in", d.value("isLogin", false)}, {"name", clean(str(d, "uname", "游客"), 64)}};
}

Json Api::qr() {
    auto d = request("/x/passport-login/web/qrcode/generate", {}, false, true);
    auto u = str(d, "url");
    if(u.rfind("https://", 0) || u.size() > 1024 || str(d, "qrcode_key").size() > 256)
        throw std::runtime_error("登录二维码响应无效");
    return {{"url", u}, {"key", d.at("qrcode_key")}};
}

Json Api::poll(const std::string &key) {
    if(key.empty() || key.size() > 256) throw std::runtime_error("二维码无效");
    // 这一趟的 Set-Cookie 由 curl 直接落进 jar,我们一个字段都不解析。
    auto d = request("/x/passport-login/web/qrcode/poll", {{"qrcode_key", key}}, false, true);
    return {{"code", number(d, "code", -1)}};
}

void Api::logout() {
    std::error_code ec;
    std::filesystem::remove(cookie_jar_path(), ec);
}

std::string Api::poster(const Json &v) {
    auto id = video_id(str(v, "bvid"));
    auto u = str(v, "pic");
    if(u.rfind("//", 0) == 0) u = "https:" + u;
    if(u.rfind("http://", 0) == 0) u = "https://" + u.substr(7);
    if(id.empty() || !media_url(u)) return "";
    const auto dir = std::filesystem::path(data_dir()) / "posters";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const auto path = dir / (id + ".png");
    if(std::filesystem::is_regular_file(path, ec)) return path.string();

    std::vector<std::filesystem::directory_entry> files;
    for(auto &e : std::filesystem::directory_iterator(dir, ec))
        if(e.is_regular_file() && e.path().extension() == ".png") files.push_back(e);
    std::sort(files.begin(), files.end(),
              [](auto &a, auto &b) { return a.last_write_time() < b.last_write_time(); });
    while(files.size() >= 60) {
        std::filesystem::remove(files.front(), ec);
        files.erase(files.begin());
    }

    u += "@192w_108h_1c.png";
    // with_cookies=false:封面走的是 CDN,不带任何登录凭据。
    auto r = transport_(u, {kUserAgent, kReferer}, false);
    if(r.status != 200 || r.body.size() < 24 ||
       r.body.compare(0, 8, std::string("\x89PNG\r\n\x1a\n", 8)) != 0)
        return "";
    auto dim = [&](int pos) {
        uint32_t n = 0;
        for(int i = 0; i < 4; i++) n = n * 256 + (unsigned char)r.body[pos + i];
        return n;
    };
    if(dim(16) > 256 || dim(20) > 256) return "";
    if(!write_atomic(path.string(), r.body)) return "";
    return path.string();
}

}  // namespace bili
