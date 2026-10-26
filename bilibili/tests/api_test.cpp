// B 站接口层的主机回归。跑法见 ../README.md。
//
// 分两段:不带参数的纯逻辑断言(WBI 签名、BV 号解析、文本裁剪、CDN 白名单、错误码、
// cookie 作用域),以及 --live 打真实接口。上游同名测试里那些解析 Set-Cookie 的断言
// 已经删掉 —— 这边 cookie 交给 curl 自己的 jar,app 一个字段都不解析。
#include "api.h"

#include <cassert>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace bili;

namespace {

HttpResponse ok(std::string body) { return HttpResponse{200, std::move(body), {}}; }

// mixin() 要一张 64 字符的原始表,这里给一对能拼出 64 位的假 wbi_url。
const Json kNav = {{"code", -101},
                   {"data",
                    {{"isLogin", false},
                     {"wbi_img",
                      {{"img_url", "https://i0.hdslb.com/bfs/wbi/0123456789abcdef0123456789abcdef.png"},
                       {"sub_url", "https://i0.hdslb.com/bfs/wbi/fedcba9876543210fedcba9876543210.png"}}}}}};

int live_api() {
    try {
        Api live;
        auto home = live.popular(1);
        std::cout << "popular=" << home.at("items").size() << std::endl;
        auto d = live.detail(home["items"][0]["bvid"]);
        auto stream = live.stream(d["bvid"], d["pages"][0]["cid"]);
        std::cout << "pages=" << d["pages"].size() << " quality=" << stream.quality
                  << " duration=" << stream.duration << std::endl;
        auto search = live.search("processing", 1);
        std::cout << "search=" << search.at("items").size() << std::endl;
        auto vertical = live.portrait(1);
        for(auto &v : vertical["items"]) assert(v["width"] > 0 && v["height"] > v["width"]);
        std::cout << "portrait=" << vertical["items"].size() << std::endl;
        auto p = live.poster(home["items"][0]);
        std::cout << "poster=" << (!p.empty()) << std::endl;
        auto me = live.account();
        std::cout << "account=" << me["name"].get<std::string>() << " logged_in="
                  << me["logged_in"].get<bool>() << std::endl;
        auto qr = live.qr();
        auto state = live.poll(qr["key"]);
        std::cout << "qr_generated=1 pending_code=" << state.at("code") << std::endl;
        return 0;
    } catch(const std::exception &e) {
        std::cerr << e.what() << std::endl;
        return 1;
    }
}

// --stream:只要一条完整的 360p 直链。设备上 ffmpeg 播不动时,拿它手工复现那条命令。
int dump_stream() {
    Api live;
    auto home = live.popular(1);
    auto d = live.detail(home["items"][0]["bvid"]);
    auto s = live.stream(d["bvid"], d["pages"][0]["cid"]);
    std::cout << d["bvid"] << " " << d["pages"][0]["cid"] << " q" << s.quality << std::endl;
    std::cout << s.url << std::endl;
    return 0;
}

}  // namespace

int main(int argc, char **argv) {
    if(argc == 2 && std::string(argv[1]) == "--live") return live_api();
    if(argc == 2 && std::string(argv[1]) == "--stream") return dump_stream();

    // ---- 纯函数 ------------------------------------------------------------
    assert(video_id("https://www.bilibili.com/video/BV14Dho6WE66/?p=1") == "BV14Dho6WE66");
    assert(video_id("BV14Dho6WE66extra").empty());
    assert(clean("<em class='keyword'>视频</em>&amp;test") == "视频&test");
    assert(clean("一二三", 4) == "一");

    assert(media_url("https://abc.bilivideo.com/test.mp4?a=1"));
    for(auto s : {"file:///etc/passwd", "https://abc.bilivideo.com.evil.test/x",
                  "https://user@abc.bilivideo.com/x", "https://127.0.0.1/x",
                  "https://abc.bilivideo.com/x\r\nHeader:1"})
        assert(!media_url(s));

    assert(sign({{"foo", "a!b(c)*'"}, {"bar", "hello world"}}, "test", 1700000000) ==
           "bar=hello%20world&foo=abc&wts=1700000000&w_rid=bbf7ed1a7181005cf63f307ce8915bfb");

    auto v = summary({{"bvid", "BV14Dho6WE66"},
                      {"title", "<em>测试</em>"},
                      {"duration", "07:16"},
                      {"author", "UP主"}});
    assert(v["title"] == "测试" && v["author"] == "UP主" && v["duration"] == 436);
    assert(v["width"] == 0 && v["height"] == 0);

    v = summary({{"bvid", "BV14Dho6WE66"},
                 {"dimension", {{"width", 1920}, {"height", 1080}, {"rotate", 90}}}});
    assert(v["width"] == 1080 && v["height"] == 1920);

    bool rejected = false;
    try { summary({{"title", "没有 BV 号"}}); } catch(...) { rejected = true; }
    assert(rejected);

    // ---- 竖屏筛选:跨 3 个接口页,只留真的竖屏且去重 --------------------------
    int batches = 0;
    Api vertical([&](const std::string &u, const std::vector<std::string> &, bool) -> HttpResponse {
        ++batches;
        assert(u.find("pn=" + std::to_string(batches)) != std::string::npos);
        return ok(Json{{"code", 0},
                       {"data",
                        {{"no_more", false},
                         {"list", Json::array({
                                      {{"bvid", "BV14Dho6WE66"},
                                       {"dimension", {{"width", 1080}, {"height", 1920}}}},
                                      {{"bvid", "BV1XLhd6tEZ3"},
                                       {"dimension", {{"width", 1920}, {"height", 1080}}}},
                                      {{"bvid", "BV1qdey6GE1x"},
                                       {"dimension", {{"width", 1080}, {"height", 1080}}}},
                                      {{"bvid", "BV1R5hH6cEje"}},
                                  })}}}}.dump());
    });
    auto filtered = vertical.portrait(1);
    assert(batches == 3 && filtered["items"].size() == 1 && filtered["more"] == true);
    assert(vertical.portrait(35)["items"].empty() && batches == 3);

    int end_calls = 0;
    Api end([&](const std::string &u, const std::vector<std::string> &, bool) -> HttpResponse {
        ++end_calls;
        assert(u.find("pn=100") != std::string::npos);
        return ok("{\"code\":0,\"data\":{\"list\":[],\"no_more\":false}}");
    });
    assert(end.portrait(34)["more"] == false && end_calls == 1);

    // ---- WBI 签名:nav 只取一次;playurl 带 w_rid;API 请求都带 cookie --------
    int nav_requests = 0;
    bool signed_seen = false, cookie_seen = false;
    Api api([&](const std::string &url, const std::vector<std::string> &, bool with_cookies)
                -> HttpResponse {
        if(url.find("/nav") != std::string::npos) {
            ++nav_requests;
            return ok(kNav.dump());
        }
        if(url.find("playurl") != std::string::npos) {
            signed_seen = url.find("w_rid=") != std::string::npos;
            cookie_seen = with_cookies;
            Json d = {{"quality", 16},
                      {"timelength", 436000},
                      {"durl", Json::array({Json{{"url", "https://abc.bilivideo.com/video.mp4"}}})}};
            return ok(Json{{"code", 0}, {"data", d}}.dump());
        }
        if(url.find("/poll") != std::string::npos) return ok("{\"code\":0,\"data\":{\"code\":0}}");
        if(url.find("popular") != std::string::npos)
            return ok("{\"code\":-352,\"message\":\"risk check\"}");
        throw std::runtime_error("Unexpected request");
    });

    auto s = api.stream("BV14Dho6WE66", 42);
    assert(s.quality == 16 && s.duration == 436 && signed_seen && cookie_seen);
    api.stream("BV14Dho6WE66", 42);
    assert(nav_requests == 1);
    assert(api.poll("key")["code"] == 0);

    rejected = false;
    try {
        api.popular(1);
    } catch(const std::exception &e) {
        rejected = std::string(e.what()).find("-352") != std::string::npos;
    }
    assert(rejected);

    rejected = false;
    try { api.stream("不是BV号", 42); } catch(...) { rejected = true; }
    assert(rejected);

    // DASH-only(没有 durl)/ 源地址不在白名单 —— 上游这里也是直接报错不做。
    Api dash([&](const std::string &url, const std::vector<std::string> &, bool) -> HttpResponse {
        if(url.find("/nav") != std::string::npos) return ok(kNav.dump());
        return ok("{\"code\":0,\"data\":{\"quality\":16,\"dash\":{}}}");
    });
    rejected = false;
    try { dash.stream("BV14Dho6WE66", 42); } catch(...) { rejected = true; }
    assert(rejected);

    Api bad_url([&](const std::string &url, const std::vector<std::string> &, bool) -> HttpResponse {
        if(url.find("/nav") != std::string::npos) return ok(kNav.dump());
        Json d = {{"quality", 16},
                  {"timelength", 1000},
                  {"durl", Json::array({Json{{"url", "https://evil.test/x.mp4"}}})}};
        return ok(Json{{"code", 0}, {"data", d}}.dump());
    });
    rejected = false;
    try { bad_url.stream("BV14Dho6WE66", 42); } catch(...) { rejected = true; }
    assert(rejected);

    // 非 360p 的响应也该拒绝(quality 22 = 720p)。
    Api hi_q([&](const std::string &url, const std::vector<std::string> &, bool) -> HttpResponse {
        if(url.find("/nav") != std::string::npos) return ok(kNav.dump());
        Json d = {{"quality", 22},
                  {"timelength", 1000},
                  {"durl", Json::array({Json{{"url", "https://abc.bilivideo.com/v.mp4"}}})}};
        return ok(Json{{"code", 0}, {"data", d}}.dump());
    });
    rejected = false;
    try { hi_q.stream("BV14Dho6WE66", 42); } catch(...) { rejected = true; }
    assert(rejected);

    // ---- 搜索:输入本身就是 BV 号时走详情,不发检索请求 ----------------------
    Api bv([&](const std::string &url, const std::vector<std::string> &, bool) -> HttpResponse {
        if(url.find("/x/web-interface/view") == std::string::npos)
            throw std::runtime_error("Unexpected request");
        Json page = {{"cid", 42}, {"part", "P1"}, {"duration", 60}};
        Json d = {{"bvid", "BV14Dho6WE66"},
                  {"title", "<em>标题</em>"},
                  {"desc", "简介"},
                  {"pages", Json::array({page})}};
        return ok(Json{{"code", 0}, {"data", d}}.dump());
    });
    auto found = bv.search("BV14Dho6WE66", 1);
    assert(found["items"].size() == 1 && found["items"][0]["title"] == "标题" &&
           found["more"] == false);

    std::cout << "PASS WBI、BV 号解析、文本裁剪、CDN 白名单、竖屏筛选、错误码、cookie 作用域\n";
    return 0;
}
