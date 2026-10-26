#include "net.h"

#include <httplib/httplib.h>

#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <unistd.h>

// 上游这一层是 fork 一个 wget 子进程。设备上没有 wget(只有 curl),所以换成
// cpp-httplib + OpenSSL,签名与语义保持不变,emby_client.cpp 才能几乎逐字搬过来。
namespace c1 {
namespace {

std::atomic<bool> g_canceled{false};
std::atomic<int> g_timeout_ms{20000};

constexpr const char *kCaBundle = "/etc/ssl/certs/ca-certificates.crt";
// 与上游那 1048576 的上限一致:错误页/被劫持的响应不能把内存吃光。
constexpr size_t kMaxBody = 1u << 20;

void split_url(const std::string &url, std::string &orig, std::string &path) {
    const size_t scheme = url.find("://");
    const size_t host_end =
        scheme == std::string::npos ? std::string::npos : url.find('/', scheme + 3);
    if(host_end == std::string::npos) {
        orig = url;
        path = "/";
        return;
    }
    orig = url.substr(0, host_end);
    path = url.substr(host_end);
}

// "Key: Value" → ("Key","Value")。上游就是以整行字符串传进来的。
bool split_header(const std::string &line, std::string &key, std::string &value) {
    const size_t colon = line.find(':');
    if(colon == std::string::npos) return false;
    key = line.substr(0, colon);
    size_t start = colon + 1;
    while(start < line.size() && (line[start] == ' ' || line[start] == '\t')) ++start;
    value = line.substr(start);
    return !key.empty();
}

void configure_client(httplib::Client &client) {
    client.set_follow_location(true);
    client.set_connection_timeout(5, 0);
    client.set_read_timeout(20, 0);
    client.set_write_timeout(20, 0);
    // 绝对不能关证书校验 —— 关了等于谁都能中间人改写响应,而这里走的是登录 token。
    client.enable_server_certificate_verification(true);
    if(access(kCaBundle, R_OK) == 0) client.set_ca_cert_path(kCaBundle);
}

// 同一 origin 上串行发请求。调用方本来就是后台线程,重新握手的代价远小于并发带来的
// 状态问题;client 一旦建出来就不删,这样 cancel_requests 能拿到同一个对象去 stop()。
//
// 两张表都放在文件作用域:http() 要按 origin 取,而 cancel_requests() 要遍历全部把
// 在飞的连接掐掉 —— 建在函数局部 static 里的话外面够不着。
std::mutex g_registry_mutex;
std::map<std::string, std::unique_ptr<std::mutex>> g_origin_mutexes;
std::map<std::string, std::unique_ptr<httplib::Client>> g_clients;

std::mutex &client_mutex(const std::string &orig) {
    std::lock_guard<std::mutex> lock(g_registry_mutex);
    auto &slot = g_origin_mutexes[orig];
    if(!slot) slot.reset(new std::mutex());
    return *slot;
}

httplib::Client &client_for(const std::string &orig) {
    std::lock_guard<std::mutex> lock(g_registry_mutex);
    auto &slot = g_clients[orig];
    if(!slot) {
        slot.reset(new httplib::Client(orig));
        configure_client(*slot);
    }
    return *slot;
}

// 掐断所有在飞请求:httplib 的 stop() 会让当前 recv 立刻返回。只碰 socket,不动
// 各 origin 的串行锁,所以和 http() 里持锁的请求不构成死锁。
void stop_all_clients() {
    std::lock_guard<std::mutex> lock(g_registry_mutex);
    for(auto &kv : g_clients)
        if(kv.second) kv.second->stop();
}

bool should_stop(const std::atomic<bool> *cancel) {
    return g_canceled.load() || (cancel && cancel->load());
}

}  // namespace

std::string data() {
    const char *p = getenv("STREAMPLAYER_DATA");
    if(p && *p) return p;
    const char *home = getenv("HOME");
    return std::string(home && *home ? home : ".") + "/.typix-streamplayer";
}

std::string read_file(const std::string &path, size_t limit) {
    std::ifstream f(path, std::ios::binary);
    if(!f) throw std::runtime_error("File unavailable: " + path);
    std::string out;
    char buf[4096];
    while(f) {
        f.read(buf, sizeof buf);
        out.append(buf, (size_t)f.gcount());
        if(out.size() > limit) throw std::runtime_error("Response exceeds size limit");
    }
    return out;
}

void save_private(const std::string &path, const std::string &body) {
    std::error_code ec;
    auto parent = std::filesystem::path(path).parent_path();
    if(!parent.empty()) std::filesystem::create_directories(parent, ec);
    std::string tmp = path + ".XXXXXX";
    std::vector<char> name(tmp.begin(), tmp.end());
    name.push_back(0);
    int fd = mkstemp(name.data());
    if(fd < 0) throw std::runtime_error("Cannot create configuration");
    size_t off = 0;
    while(off < body.size()) {
        ssize_t w = write(fd, body.data() + off, body.size() - off);
        if(w <= 0) {
            close(fd);
            unlink(name.data());
            throw std::runtime_error("Cannot save configuration");
        }
        off += (size_t)w;
    }
    if(fsync(fd) < 0) {
        close(fd);
        unlink(name.data());
        throw std::runtime_error("Cannot sync configuration");
    }
    close(fd);
    if(rename(name.data(), path.c_str())) {
        unlink(name.data());
        throw std::runtime_error("Cannot replace configuration");
    }
}

std::string encode(const std::string &s) {
    std::string o;
    const char *h = "0123456789ABCDEF";
    for(unsigned char c : s) {
        if(isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            o += (char)c;
        } else {
            o += '%';
            o += h[c >> 4];
            o += h[c & 15];
        }
    }
    return o;
}

std::string origin(const std::string &u) {
    if(u.rfind("http://", 0) && u.rfind("https://", 0))
        throw std::runtime_error("Use an http:// or https:// server address");
    if(u.find_first_of("\r\n\t ") != std::string::npos)
        throw std::runtime_error("Invalid server address");
    const size_t scheme = u.find("://");
    auto p = u.find('/', scheme + 3);
    auto o = u.substr(0, p);
    if(o.find('@') != std::string::npos || o.find('?') != std::string::npos ||
       o.find('#') != std::string::npos || o.size() <= scheme + 3)
        throw std::runtime_error("Invalid server address");
    return o;
}

Response http(const std::string &method, const std::string &url,
              const std::vector<std::string> &headers, const std::string &body,
              const std::atomic<bool> *cancel) {
    const std::string orig = origin(url);
    std::string req_path;
    {
        std::string o;
        split_url(url, o, req_path);
    }

    httplib::Headers hs;
    for(const auto &line : headers) {
        if(line.find_first_of("\r\n") != std::string::npos)
            throw std::runtime_error("Invalid HTTP header");
        std::string key, value;
        if(split_header(line, key, value)) hs.emplace(key, value);
    }

    Response r;
    bool overflow = false;
    // 读完响应头就决定要不要收体:非 2xx 也照收一段(调用方要拿状态码),但绝不
    // 无上限地收。
    auto on_content = [&](const char *data, size_t length) {
        if(should_stop(cancel)) return false;
        if(r.body.size() + length > kMaxBody) {
            overflow = true;
            return false;
        }
        r.body.append(data, length);
        return true;
    };

    httplib::Client &client = client_for(orig);
    std::mutex &lock = client_mutex(orig);
    std::lock_guard<std::mutex> guard(lock);
    // 超时可以在请求时改;放在锁里设,避免和同 origin 上的另一个请求抢改同一个 client。
    const int tmo = g_timeout_ms.load();
    client.set_read_timeout(tmo / 1000, (tmo % 1000) * 1000);
    client.set_write_timeout(tmo / 1000, (tmo % 1000) * 1000);

    httplib::Result res;
    if(method == "GET") {
        res = client.Get(req_path, hs, on_content);
    } else if(method == "DELETE") {
        // httplib 0.57 的 Client::Delete 没有带 ContentReceiver 的重载,手搓一个
        // Request 走通用 send(),好让 DELETE 也吃到那个带 1 MiB 上限的收体回调。
        httplib::Request req;
        req.method = "DELETE";
        req.path = req_path;
        req.headers = hs;
        req.content_receiver = [&](const char *d, size_t n, size_t, size_t) {
            return on_content(d, n);
        };
        res = client.send(req);
    } else if(method == "PUT") {
        res = client.Put(req_path, hs, body, "application/json", on_content);
    } else if(method == "POST") {
        // Emby 的 AuthenticateByName/PlaybackInfo 都是 application/json。
        std::string ctype = "application/json";
        auto it = hs.find("Content-Type");
        if(it != hs.end()) ctype = it->second;
        res = client.Post(req_path, hs, body, ctype, on_content);
    } else {
        throw std::runtime_error("Unsupported HTTP method");
    }

    if(should_stop(cancel)) throw std::runtime_error("Request canceled");
    if(overflow) throw std::runtime_error("Request timed out or response too large");
    if(!res) throw std::runtime_error("Network/TLS failed. Check Wi-Fi, server and clock.");

    r.status = res->status;
    auto range = res->headers.equal_range("Set-Cookie");
    for(auto it = range.first; it != range.second; ++it)
        if(r.set_cookies.size() < 32 && it->second.size() < 4096)
            r.set_cookies.push_back(it->second);
    return r;
}

Json request(const std::string &m, const std::string &u,
             const std::vector<std::string> &h, const Json &body) {
    auto r = http(m, u, h, body.is_null() ? "" : body.dump());
    if(r.status < 200 || r.status >= 300)
        throw std::runtime_error("Server returned HTTP " + std::to_string(r.status));
    if(r.body.empty()) return Json::object();
    return Json::parse(r.body);
}

void cancel_requests() {
    g_canceled = true;
    // 把在飞的请求掐掉:httplib 的 stop() 会让当前 recv 立刻返回。
    stop_all_clients();
}

void reset_requests(int timeout_ms) {
    g_timeout_ms = timeout_ms;
    g_canceled = false;
}

}  // namespace c1
