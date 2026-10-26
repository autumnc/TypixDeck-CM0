#pragma once

// 上游 WeReadHttpClient 是 ESP32 的 esp_http_client / wolfSSL 直连(见
// third_party/weread/src/WeReadHttpClient.h.upstream)。接口原样保留,实现换成
// cpp-httplib(工程里已经在用,自带 OpenSSL + keep-alive)。
//
// 两处和上游不同,都是为了适配这边:
//   1. options.readBuffer/readBufferSize 收下但不用 —— 那是给固件省堆内存的
//      调用方缓冲,httplib 自己有接收回调,不需要。
//   2. 证书校验开着。上游 wolfSSL 那条路 setInsecure() 是关掉的,这边设备上有
//      完整的 CA( /etc/ssl/certs/ca-certificates.crt ),没有理由不校验。

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>

namespace WeReadHttpClient {

using DataCallback = std::function<bool(const uint8_t *data, size_t len)>;
using HeaderCallback = std::function<void(const char *name, const char *value)>;

enum class Result : uint8_t {
    Ok,
    NetworkError,
    Aborted,
};

struct Header {
    const char *name;
    const char *value;
};

struct RequestOptions {
    const char *method = "GET";
    const uint8_t *body = nullptr;
    size_t bodySize = 0;
    const Header *headers = nullptr;
    size_t headerCount = 0;
    int timeoutMs = 60000;
    uint8_t *readBuffer = nullptr;
    size_t readBufferSize = 0;
};

struct HttpsUrlView {
    const char *host = nullptr;
    size_t hostLength = 0;
    const char *path = nullptr;
};

// 一条连接。同一个 Session 连着同一个 host 时复用连接(httplib 内部保持
// keep-alive),换 host 就重建。
class Session {
public:
    Session();
    ~Session();
    Session(const Session &) = delete;
    Session &operator=(const Session &) = delete;

    bool reusable();
    void reset();
    void clearStats();
    uint32_t newConnections() const;
    uint32_t reusedRequests() const;

private:
    friend Result request(Session &session, const char *url, const RequestOptions &options,
                          const DataCallback &onData, const HeaderCallback &onHeader, int &status);

    struct Impl;
    std::unique_ptr<Impl> impl;
};

// 拆 https://host/path。不是 https、host 为空、或 host 里有非法字符都算失败。
bool parseHttpsUrl(const char *url, HttpsUrlView &view);
bool extractHttpsHost(const char *url, char *host, size_t hostSize);

// 网卡上有没有一个起着、有地址的非回环接口。上游拿它避免在断网时白等超时。
bool networkReady();

Result request(const char *url, const RequestOptions &options, const DataCallback &onData,
               const HeaderCallback &onHeader, int &status);
Result request(Session &session, const char *url, const RequestOptions &options, const DataCallback &onData,
               const HeaderCallback &onHeader, int &status);

}  // namespace WeReadHttpClient
