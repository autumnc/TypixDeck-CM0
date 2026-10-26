#pragma once

#include <atomic>
#include <cstddef>
#include <string>
#include <vector>

// 用 curl 子进程发一次 HTTP 请求。
//
// 为什么不是 libcurl/httplib:weather 那条路已经在设备上跑通(fork/exec/poll 的模板),
// 不用往静态产物里再塞一份 TLS 栈;设备上本来就装了 curl 8.21(带 OpenSSL/zlib/nghttp2)。
struct HttpResponse {
    int status = 0;      // HTTP 状态码;0 表示根本没拿到响应(见 error)
    std::string body;    // 响应正文
    std::string error;   // 非空 = 失败原因(替 UI 写好的中文)
};

// post_body 非空则用 POST(-d 表单体)。
// cookie_jar 非空时带 -b/-c:domain 匹配和过期交给 curl 自己管,登录态就存在这个文件里。
// with_cookies=false 的调用方(封面、CDN)一个字节的凭据都拿不到。
HttpResponse curl_request(const std::string &url,
                          const std::vector<std::string> &headers,
                          const std::string &post_body = std::string(),
                          const std::string &cookie_jar = std::string(),
                          size_t max_bytes = 8U * 1024U * 1024U,
                          const std::atomic<bool> *cancel = nullptr);

// 进程级取消开关。api.cpp 的默认 transport 拿不到逐请求的 cancel 指针,后台任务取消时
// 置上它,正在跑的那条 curl 会当场被掐掉。同一时刻只跑一个后台任务,一个开关就够。
void http_cancel_set(bool on);
bool http_cancelled();

// RFC 3986 的 percent-encode(只放行 unreserved),WBI 签名和查询串都用它。
std::string url_encode(const std::string &s);

// 取出 "scheme://host[:port]" 这一段;不是 http/https、或带了 userinfo/路径外的东西就抛异常。
std::string url_origin(const std::string &url);
