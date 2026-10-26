#pragma once

#include <functional>
#include <string>
#include <vector>

// 走 curl 子进程的 HTTP 客户端。和 flomo 那份同一个路子:静态链 OpenSSL 太沉,而
// 设备上 curl 是现成的,-sS 拿正文、-w 在尾巴上追加状态码。这里比 flomo 多一样:
// SSE 流式读取(chat 接口要打字机效果,等整段回来再画体验差太多)。

struct HttpResult {
    bool ok = false;
    int status = 0;
    std::string body;
    std::string error;
};

// headers 传 "Name: value"。body 非空时自动加 Content-Type: application/json。
HttpResult http_request(const std::string &method, const std::string &url,
                        const std::vector<std::string> &headers, const std::string &body);

struct SseCallbacks {
    // 每收到一段增量正文调用一次(在调用者线程里,不要在里面做重活)。
    std::function<void(const std::string &)> on_delta;
    // 返回 true 表示外部要求中止(用户按了 Esc / 要退出)。
    std::function<bool()> abort;
};

struct SseResult {
    bool ok = false;
    int status = 0;
    std::string text;         // 累积起来的完整正文
    std::string error;
    bool cancelled = false;
};

// OpenAI 兼容的 chat/completions 流式请求:逐行解析 `data: {...}`,取
// choices[0].delta.content 拼起来。非 200 时不进 SSE 分支,把整个正文当错误报出去。
SseResult http_stream_sse(const std::string &url, const std::vector<std::string> &headers,
                          const std::string &body, const SseCallbacks &cb);
