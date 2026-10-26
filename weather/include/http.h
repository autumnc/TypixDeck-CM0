#pragma once

#include <string>
#include <vector>

struct HttpResult {
    // ok = 「curl 跑完了并给出状态码」;HTTP 4xx/5xx 同样算 ok,状态看 status。
    // ok 为 false 时 error 是可以直接显示给用户的失败原因。
    bool ok = false;
    int status = 0;
    std::string body;
    std::string error;
};

// 跑一次 curl 子进程取 HTTP 响应。
//
// 自己 fork/exec 而不是用 pjournal 的 process_utils:那个 run_capture 把子进程
// stdin 接到 /dev/null,而这里要保证 JWT 只出现在 argv(它必须进 Authorization 头,
// 没别的办法),所以进程列表里能看到 —— 这是可接受的:token 有效期只开 1 小时,
// 而且不含任何长期密钥(私钥始终留在文件里,不进命令行)。
//
// 加 --compressed:和风天气的响应默认 gzip,curl 自己解。
HttpResult http_get(const std::string &url, const std::vector<std::string> &headers);
