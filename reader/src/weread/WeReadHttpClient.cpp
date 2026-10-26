#include "WeReadHttpClient.h"

#include <httplib.h>

#include <cctype>
#include <cstring>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

#include "Logging.h"

namespace WeReadHttpClient {

namespace {

constexpr const char *kCaBundle = "/etc/ssl/certs/ca-certificates.crt";
// 上游把 options.timeoutMs 当整体超时用(建连 + 读写一把梭)。这边拆开:断网由
// networkReady() 提前挡掉,剩下的连不上(路由不通/端口黑洞)照着 60 秒干等没意义,
// 10 秒足够判定。读写仍旧照调用方给的预算来。
constexpr int kConnectTimeoutMs = 10000;

// 上游 runRequest 里 esp_http_client_set_header 先无条件塞一个 UA,紧接着又把
// options.headers 逐条设一遍 —— 效果就是调用方的 UA 说了算。这里等价:调用方没给
// 才补一个。
constexpr const char *kDefaultUserAgent = "TypixReader/1.0";

bool headerPresent(const Header *headers, size_t count, const char *name) {
    for(size_t i = 0; i < count; ++i) {
        if(headers[i].name && ::strcasecmp(headers[i].name, name) == 0) return true;
    }
    return false;
}

// 复用连接时超时要跟着这一次请求走,不能沿用上一条的。
void applyTimeouts(httplib::Client &client, int timeoutMs) {
    const time_t budget = timeoutMs > 0 ? timeoutMs : 1;
    client.set_read_timeout(0, static_cast<time_t>(budget) * 1000);
    client.set_write_timeout(0, static_cast<time_t>(budget) * 1000);
}

}  // namespace

struct Session::Impl {
    std::unique_ptr<httplib::Client> client;
    std::string host;
    uint32_t newConnections = 0;
    uint32_t reusedRequests = 0;
};

bool parseHttpsUrl(const char *url, HttpsUrlView &view) {
    view = {};
    static constexpr char kPrefix[] = "https://";
    if(!url || ::strncmp(url, kPrefix, sizeof(kPrefix) - 1) != 0 || ::strchr(url, '\r') || ::strchr(url, '\n') ||
       ::strchr(url, '#')) {
        return false;
    }
    view.host = url + sizeof(kPrefix) - 1;
    view.path = ::strchr(view.host, '/');
    if(!view.path || view.path == view.host || view.host[0] == '.' || view.path[-1] == '.') return false;
    view.hostLength = static_cast<size_t>(view.path - view.host);
    bool previousDot = false;
    for(size_t i = 0; i < view.hostLength; ++i) {
        const unsigned char value = static_cast<unsigned char>(view.host[i]);
        if(!std::isalnum(value) && value != '.' && value != '-') return false;
        if(value == '.' && previousDot) return false;
        previousDot = value == '.';
    }
    return true;
}

bool extractHttpsHost(const char *url, char *host, size_t hostSize) {
    HttpsUrlView view;
    if(!host || hostSize < 2 || !parseHttpsUrl(url, view) || view.hostLength >= hostSize) return false;
    for(size_t i = 0; i < view.hostLength; ++i) {
        host[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(view.host[i])));
    }
    host[view.hostLength] = '\0';
    return true;
}

bool networkReady() {
    struct ifaddrs *head = nullptr;
    if(::getifaddrs(&head) != 0) return false;
    bool ready = false;
    for(struct ifaddrs *it = head; it && !ready; it = it->ifa_next) {
        if(!it->ifa_addr || it->ifa_addr->sa_family != AF_INET) continue;
        if(!(it->ifa_flags & IFF_UP) || !(it->ifa_flags & IFF_RUNNING)) continue;
        if(it->ifa_flags & IFF_LOOPBACK) continue;
        const auto *addr = reinterpret_cast<const struct sockaddr_in *>(it->ifa_addr);
        if(addr->sin_addr.s_addr == htonl(INADDR_ANY)) continue;
        ready = true;
    }
    ::freeifaddrs(head);
    return ready;
}

Session::Session() : impl(std::make_unique<Impl>()) {}

Session::~Session() = default;

bool Session::reusable() {
    return impl && impl->client && !impl->host.empty();
}

void Session::reset() {
    if(!impl) return;
    impl->client.reset();
    impl->host.clear();
}

void Session::clearStats() {
    if(!impl) return;
    impl->newConnections = 0;
    impl->reusedRequests = 0;
}

uint32_t Session::newConnections() const {
    return impl ? impl->newConnections : 0;
}

uint32_t Session::reusedRequests() const {
    return impl ? impl->reusedRequests : 0;
}

Result request(const char *url, const RequestOptions &options, const DataCallback &onData,
               const HeaderCallback &onHeader, int &status) {
    if(!networkReady()) {
        status = -1;
        LOG_INF("HTTP", "Request skipped: Wi-Fi not ready");
        return Result::NetworkError;
    }
    Session session;
    return request(session, url, options, onData, onHeader, status);
}

Result request(Session &session, const char *url, const RequestOptions &options, const DataCallback &onData,
               const HeaderCallback &onHeader, int &status) {
    status = -1;
    if(!networkReady()) {
        LOG_INF("HTTP", "Request skipped: Wi-Fi not ready");
        return Result::NetworkError;
    }
    if(!url || !options.method ||
       (::strcmp(options.method, "GET") != 0 && ::strcmp(options.method, "POST") != 0) ||
       (options.bodySize > 0 && !options.body) || (options.headerCount > 0 && !options.headers) ||
       options.timeoutMs <= 0) {
        return Result::NetworkError;
    }

    HttpsUrlView view;
    if(!parseHttpsUrl(url, view)) return Result::NetworkError;
    const std::string host(view.host, view.hostLength);
    const std::string path(view.path);

    Session::Impl &impl = *session.impl;
    if(impl.client && impl.host != host) {
        LOG_INF("HTTP", "TLS host switch: %s -> %s", impl.host.c_str(), host.c_str());
        session.reset();
    }

    const bool reused = impl.client != nullptr;
    if(!reused) {
        impl.client = std::make_unique<httplib::Client>("https://" + host);
        httplib::Client &client = *impl.client;
        // 3xx 由 WeReadClient 自己解(它要按 redirect 换 referer/host、还限次数),
        // 让 httplib 跟了就看不到了。
        client.set_follow_location(false);
        client.set_keep_alive(true);
        client.set_connection_timeout(0, kConnectTimeoutMs * 1000);
        // 绝对不能关证书校验 —— 关了这个 app 送出去的是登录 cookie。
        client.enable_server_certificate_verification(true);
        if(::access(kCaBundle, R_OK) == 0) client.set_ca_cert_path(kCaBundle);
        impl.host = host;
    }
    applyTimeouts(*impl.client, options.timeoutMs);
    if(reused) {
        ++impl.reusedRequests;
    } else {
        ++impl.newConnections;
    }

    httplib::Headers headers;
    if(!headerPresent(options.headers, options.headerCount, "User-Agent"))
        headers.emplace("User-Agent", kDefaultUserAgent);
    for(size_t i = 0; i < options.headerCount; ++i) {
        const Header &header = options.headers[i];
        if(!header.name || !header.value) return Result::NetworkError;
        headers.emplace(header.name, header.value);
    }

    bool aborted = false;
    const auto receiver = [&onData, &aborted](const char *data, size_t length) {
        if(aborted || !onData || length == 0) return true;
        if(!onData(reinterpret_cast<const uint8_t *>(data), length)) {
            aborted = true;
            return false;
        }
        return true;
    };

    // 状态码和响应头必须在 body 之前交出去。上游 esp_http_client 就是先给头再给体,
    // 而 WeReadClient 的图像下载(onData 里那行 `if (responseStatus_ != 200) return
    // true;`)拿它当门 —— 门后到的话每个字节都会被丢掉,封面和 EPUB 插图就一个都存
    // 不下来。httplib 的 ResponseHandler 正好在读完响应头、还没读体时被调用。
    // POST 没有同时收 handler 和 receiver 的重载,只能维持旧顺序:走 POST 的那几条
    // 路径(requestOnce)不在流里看状态码,cookie 也是请求返回之后才读,所以没事。
    bool headersDelivered = false;
    httplib::Result response;
    if(::strcmp(options.method, "POST") == 0) {
        const std::string body =
            options.body ? std::string(reinterpret_cast<const char *>(options.body), options.bodySize) : std::string();
        response = impl.client->Post(path, headers, body, "application/json;charset=UTF-8", receiver);
    } else {
        const auto handler = [&status, &onHeader, &headersDelivered](const httplib::Response &res) {
            status = res.status;
            headersDelivered = true;
            if(onHeader) {
                for(const auto &header : res.headers) {
                    onHeader(header.first.c_str(), header.second.c_str());
                }
            }
            return true;
        };
        response = impl.client->Get(path, headers, handler, receiver);
    }

    if(aborted) {
        // 半路取消,连接状态不明 —— 和上游一样丢掉,下次重建。
        session.reset();
        return Result::Aborted;
    }
    if(!response) {
        if(response.error() == httplib::Error::Canceled) {
            session.reset();
            return Result::Aborted;
        }
        LOG_ERR("HTTP", "request failed: %s %s: %s", options.method, url,
                httplib::to_string(response.error()).c_str());
        session.reset();
        return Result::NetworkError;
    }

    status = response->status;
    if(onHeader && !headersDelivered) {
        for(const auto &header : response->headers) {
            onHeader(header.first.c_str(), header.second.c_str());
        }
    }
    return Result::Ok;
}

}  // namespace WeReadHttpClient
