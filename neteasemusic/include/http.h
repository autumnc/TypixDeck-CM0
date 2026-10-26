#pragma once

#include <atomic>
#include <cstddef>
#include <functional>
#include <string>

// 一次 HTTPS 请求的结果。
//
// ok 表示「请求走完了」(连上、收完响应体),和 HTTP 状态码是两回事:404 也是 ok=true,
// status=404。传输层失败(TLS 握手、超时、连接被拒)才是 ok=false,原因在 error 里。
struct HttpResponse {
    bool ok = false;
    int status = 0;
    std::string body;
    // 响应里所有 Set-Cookie 合并成的 "name=value; name2=value2"。没有就是空串。
    std::string cookies;
    std::string error;
};

// application/x-www-form-urlencoded 的 POST。body 必须是已经编码好的串。
HttpResponse http_post_form(const std::string &url, const std::string &body,
                            const std::string &cookie);

// 流式 GET 落到文件。音频一首几 MB,不能先攒进内存 —— 边收边 write。
// 只接受 2xx;写盘失败/超时都算 ok=false。调用方(工作线程)负责最后改名。
// 音频 CDN 会看 Referer,所以这两个头写死成播放页那一套。
//
// cancel 非空且被置位时立刻中断传输并返回 false —— 下载队列靠它把「用户把这条
// 删了」变成真的断开,而不是让几 MB 的无损在后面慢慢收完。已经写出去的字节留在
// path 里,由调用方删。
bool http_download_to_file(const std::string &url, const std::string &path, std::string &error,
                           const std::atomic<bool> *cancel = nullptr);

// 小体积 GET,响应体收进内存(封面这类几 KB 到几百 KB 的二进制)。
// 只接受 2xx;超过 max_bytes 直接判失败,不会把整张原图收进来再截。
//
// 和音频下载那条路分开:封面 CDN 不认 Referer,Go 版也只带一个 "Mozilla/5.0",
// 这里照抄 —— 多带个头反而可能被 CDN 挡掉。
bool http_get_bytes(const std::string &url, size_t max_bytes, std::string &body,
                    std::string &error);

// 流式 GET:每收到一块就交给 sink,sink 返回 false 表示「我写不下去了」,传输随即
// 中断并返回 false,error 为「写入播放缓存失败」。要主动停下请用 cancel —— sink 里
// 不该拿这个来取消。cancel 被置位的那次返回 false 且 error 为「已取消」。
//
// 和 http_download_to_file 的两点不同:
//   • 非 2xx 在**读完响应头时**就中断,不会把错误页喂进 sink(流式那边 sink 直接写
//     进缓存文件,喂进去就得靠调用方再删一次)。
//   • 自己一套 client,不跟 client_for 共用 —— 一条流要占住连接一整首歌,和接口
//     请求挤同一个 origin 的话,整个 app 会被卡住一首歌。
bool http_stream_get(const std::string &url,
                     const std::function<bool(const char *, size_t)> &sink,
                     const std::atomic<bool> *cancel, std::string &error);

// 从别的线程踹醒卡在 recv 里的流式请求。置 cancel 标志只在下一次收到数据时才被看见,
// 而下载线程正卡在 read 上时根本没人去看那个标志 —— 换歌不能等 20s 读超时。
// httplib 的 Client::stop() 对 in-flight 请求只做 socket shutdown,是官方给的
// 跨线程中断方式,之后这个 client 还能接着用。
void http_abort_stream(const std::string &url);

// 按 Go 的 url.Values.Encode() / url.QueryEscape 规则编码:空格变 '+',
// 其余非 [A-Za-z0-9-_.~] 的字节变 %XX(大写十六进制)。
// weapi 的 params 是 base64,里头有 + / = —— 不编码服务器解不出来。
std::string url_encode(const std::string &text);
