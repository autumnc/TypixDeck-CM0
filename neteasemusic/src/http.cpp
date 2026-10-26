#include "http.h"

#include <httplib/httplib.h>

#include <algorithm>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <unistd.h>

namespace {

const char *kUserAgent =
    "Mozilla/5.0 (X11; Linux aarch64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120 "
    "Safari/537.36";
constexpr const char *kCaBundle = "/etc/ssl/certs/ca-certificates.crt";
// 响应体上限,和 Go 版的 io.LimitReader(resp.Body, 2<<20) 一致。
constexpr size_t kMaxBody = 2u << 20;

// 把 "https://music.163.com/weapi/xxx" 拆成 ("https://music.163.com", "/weapi/xxx")。
void split_url(const std::string &url, std::string &origin, std::string &path) {
    const size_t scheme = url.find("://");
    const size_t host_end = scheme == std::string::npos ? std::string::npos : url.find('/', scheme + 3);
    if(host_end == std::string::npos) {
        origin = url;
        path = "/";
        return;
    }
    origin = url.substr(0, host_end);
    path = url.substr(host_end);
}

// httplib 的连接不是为并发复用设计的。这层锁保证同一个 origin 上同时只有一条请求在跑:
// 调用方本来就是后台工作线程,串行化带来的延迟远小于每条请求重新做一次 TLS 握手。
std::mutex &client_mutex(const std::string &origin) {
    static std::mutex map_mutex;
    static std::map<std::string, std::unique_ptr<std::mutex>> mutexes;
    std::lock_guard<std::mutex> lock(map_mutex);
    auto &slot = mutexes[origin];
    if(!slot) slot.reset(new std::mutex());
    return *slot;
}

// 所有出网 client 共用的一套配置。跳转要开(音频 CDN 会 302 到别的域名)、超时要有、
// 证书校验绝对不能关。
void configure_client(httplib::Client &client) {
    client.set_follow_location(true);
    client.set_connection_timeout(5, 0);
    client.set_read_timeout(20, 0);
    client.set_write_timeout(20, 0);
    // 绝对不能关证书校验 —— 关了等于谁都能中间人改写响应,而这个 app 往里塞的是
    // 登录 cookie。cpp-httplib 对 OpenSSL 默认就是开的,这里只是把它写死。
    client.enable_server_certificate_verification(true);
    if(access(kCaBundle, R_OK) == 0) client.set_ca_cert_path(kCaBundle);
}

httplib::Client &client_for(const std::string &origin) {
    static std::mutex map_mutex;
    static std::map<std::string, std::unique_ptr<httplib::Client>> clients;
    std::lock_guard<std::mutex> lock(map_mutex);
    auto &slot = clients[origin];
    if(!slot) {
        slot.reset(new httplib::Client(origin));
        configure_client(*slot);
    }
    return *slot;
}

// 流式音频自己一套 client 和锁。理由见 http.h:一条流占住连接一整首歌,跟接口请求
// 共用会互相堵。取消要从别的线程拿到同一个 client 对象,所以这两条查询都不长期持锁,
// 而 client 一旦建出来就不删,指针一直有效。
httplib::Client *stream_client_for(const std::string &origin, bool create) {
    static std::mutex map_mutex;
    static std::map<std::string, std::unique_ptr<httplib::Client>> clients;
    std::lock_guard<std::mutex> lock(map_mutex);
    auto it = clients.find(origin);
    if(it == clients.end()) {
        if(!create) return nullptr;
        auto &slot = clients[origin];
        slot.reset(new httplib::Client(origin));
        configure_client(*slot);
        it = clients.find(origin);
    }
    return it->second.get();
}

std::mutex &stream_mutex(const std::string &origin) {
    static std::mutex map_mutex;
    static std::map<std::string, std::unique_ptr<std::mutex>> mutexes;
    std::lock_guard<std::mutex> lock(map_mutex);
    auto &slot = mutexes[origin];
    if(!slot) slot.reset(new std::mutex());
    return *slot;
}

// "a=1; Path=/; HttpOnly" → ("a", "1")。解析不出来返回 false。
bool parse_set_cookie(const std::string &raw, std::string &name, std::string &value) {
    const size_t semi = raw.find(';');
    const std::string pair = raw.substr(0, semi == std::string::npos ? raw.size() : semi);
    const size_t eq = pair.find('=');
    if(eq == std::string::npos || eq == 0) return false;
    name = pair.substr(0, eq);
    value = pair.substr(eq + 1);
    // 名字/值两侧的空格不算内容;名字里出现空格说明这一行不是 cookie。
    while(!name.empty() && (name.back() == ' ' || name.back() == '\t')) name.pop_back();
    while(!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.erase(0, 1);
    while(!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.pop_back();
    if(name.empty() || name.find(' ') != std::string::npos) return false;
    return !value.empty();
}

}  // namespace

HttpResponse http_post_form(const std::string &url, const std::string &body,
                            const std::string &cookie) {
    HttpResponse result;
    std::string origin;
    std::string path;
    split_url(url, origin, path);

    httplib::Headers headers;
    headers.emplace("User-Agent", kUserAgent);
    headers.emplace("Referer", "http://music.163.com/");
    headers.emplace("Origin", "http://music.163.com");
    headers.emplace("Accept", "application/json, text/plain, */*");
    headers.emplace("Accept-Language", "zh-CN,zh;q=0.9");
    if(!cookie.empty()) headers.emplace("Cookie", cookie);

    std::mutex &lock = client_mutex(origin);
    std::lock_guard<std::mutex> guard(lock);
    // 走 ContentReceiver 而不是让 httplib 把响应体攒在自己内部:服务器返回一个超大
    // 响应(错误页/被劫持的页面)时,内存得有上限。超了就不再追加,body 停在 2MB ——
    // 后面 JSON 解析会因为截断而失败,报「响应解析失败」,和 Go 版 LimitReader 一个效果。
    std::string received;
    httplib::Result res = client_for(origin).Post(
        path, headers, body, "application/x-www-form-urlencoded",
        [&received](const char *data, size_t length) {
            if(received.size() < kMaxBody) {
                const size_t room = kMaxBody - received.size();
                received.append(data, length < room ? length : room);
            }
            return true;
        });
    if(!res) {
        result.error = httplib::to_string(res.error());
        return result;
    }

    result.ok = true;
    result.status = res->status;
    result.body = std::move(received);
    // httplib 的 header 比较是大小写不敏感的,这里能直接按 "Set-Cookie" 取。
    auto range = res->headers.equal_range("Set-Cookie");
    for(auto it = range.first; it != range.second; ++it) {
        std::string name;
        std::string value;
        if(!parse_set_cookie(it->second, name, value)) continue;
        if(!result.cookies.empty()) result.cookies += "; ";
        result.cookies += name + "=" + value;
    }
    return result;
}

bool http_download_to_file(const std::string &url, const std::string &path, std::string &error,
                           const std::atomic<bool> *cancel) {
    std::string origin;
    std::string req_path;
    split_url(url, origin, req_path);

    FILE *file = fopen(path.c_str(), "wb");
    if(file == nullptr) {
        error = "无法写入缓存文件";
        return false;
    }

    httplib::Headers headers;
    headers.emplace("User-Agent", kUserAgent);
    // 音频 CDN 对 Referer 挑得很细:缺了直接回 403。
    headers.emplace("Referer", "https://music.163.com/");
    headers.emplace("Accept", "*/*");

    bool io_ok = true;
    bool stopped = false;
    std::mutex &lock = client_mutex(origin);
    std::lock_guard<std::mutex> guard(lock);
    httplib::Result res = client_for(origin).Get(
        req_path, headers, [&](const char *data, size_t length) {
            if(cancel && cancel->load()) {
                stopped = true;
                return false;
            }
            if(!io_ok) return false;
            if(fwrite(data, 1, length, file) != length) {
                io_ok = false;
                return false;
            }
            return true;
        });
    // 收完先落盘再改名前,断电时至少不会留下一个改名成功、内容是空的文件。
    if(io_ok && !stopped) {
        if(fflush(file) != 0 || fsync(fileno(file)) != 0) io_ok = false;
    }
    fclose(file);

    if(stopped) {
        error = "已取消";
        return false;
    }
    if(!io_ok) {
        error = "写入缓存失败(磁盘满?)";
        return false;
    }
    if(!res) {
        error = httplib::to_string(res.error());
        return false;
    }
    if(res->status < 200 || res->status >= 300) {
        error = "HTTP " + std::to_string(res->status);
        return false;
    }
    return true;
}

bool http_get_bytes(const std::string &url, size_t max_bytes, std::string &body,
                    std::string &error) {
    std::string origin;
    std::string req_path;
    split_url(url, origin, req_path);

    httplib::Headers headers;
    // Go 版取封面就是这一个头。封面 CDN 见到不认识的 Referer 会回 403。
    headers.emplace("User-Agent", "Mozilla/5.0");
    headers.emplace("Accept", "*/*");

    body.clear();
    bool overflow = false;
    std::mutex &lock = client_mutex(origin);
    std::lock_guard<std::mutex> guard(lock);
    httplib::Result res =
        client_for(origin).Get(req_path, headers, [&](const char *data, size_t length) {
            if(overflow) return false;
            if(body.size() + length > max_bytes) {
                overflow = true;
                return false;
            }
            body.append(data, length);
            return true;
        });

    if(overflow) {
        body.clear();
        error = "响应超过上限";
        return false;
    }
    if(!res) {
        body.clear();
        error = httplib::to_string(res.error());
        return false;
    }
    if(res->status < 200 || res->status >= 300) {
        body.clear();
        error = "HTTP " + std::to_string(res->status);
        return false;
    }
    if(body.empty()) {
        error = "空响应";
        return false;
    }
    return true;
}

bool http_stream_get(const std::string &url,
                     const std::function<bool(const char *, size_t)> &sink,
                     const std::atomic<bool> *cancel, std::string &error) {
    std::string origin;
    std::string req_path;
    split_url(url, origin, req_path);

    httplib::Client *client = stream_client_for(origin, true);
    if(client == nullptr) {
        error = "无法创建连接";
        return false;
    }

    httplib::Headers headers;
    headers.emplace("User-Agent", kUserAgent);
    // 和 http_download_to_file 同一套:音频 CDN 对 Referer 挑得很细,缺了直接 403。
    headers.emplace("Referer", "https://music.163.com/");
    headers.emplace("Accept", "*/*");

    bool sink_ok = true;
    bool stopped = false;
    int bad_status = 0;
    std::mutex &lock = stream_mutex(origin);
    std::lock_guard<std::mutex> guard(lock);
    httplib::Result res = client->Get(
        req_path, headers,
        // 读完响应头就决定要不要收体:非 2xx 直接掐掉,别把错误页写进缓存文件。
        // cancel 也在这里看一眼 —— 取消可能赶在这次请求真正发出之前就到了。
        [&](const httplib::Response &response) {
            if(cancel && cancel->load()) {
                stopped = true;
                return false;
            }
            if(response.status < 200 || response.status >= 300) {
                bad_status = response.status;
                return false;
            }
            return true;
        },
        [&](const char *data, size_t length) {
            if(cancel && cancel->load()) {
                stopped = true;
                return false;
            }
            if(!sink_ok) return false;
            if(!sink(data, length)) sink_ok = false;
            return sink_ok;
        });

    if(stopped) {
        error = "已取消";
        return false;
    }
    if(!sink_ok) {
        error = "写入播放缓存失败";
        return false;
    }
    if(bad_status != 0) {
        error = "HTTP " + std::to_string(bad_status);
        return false;
    }
    if(!res) {
        error = httplib::to_string(res.error());
        return false;
    }
    return true;
}

void http_abort_stream(const std::string &url) {
    std::string origin;
    std::string req_path;
    split_url(url, origin, req_path);
    // 没建过这个 origin 的 client 就说明那条流还没走到发请求,没什么可踹的。
    httplib::Client *client = stream_client_for(origin, false);
    if(client != nullptr) client->stop();
}

std::string url_encode(const std::string &text) {
    static const char *hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(text.size() * 3);
    for(unsigned char c : text) {
        const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                                (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
                                c == '~';
        if(unreserved) {
            out.push_back((char)c);
        } else if(c == ' ') {
            out.push_back('+');
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 0x0f]);
        }
    }
    return out;
}
