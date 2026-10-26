#pragma once

#include "flomo_model.h"

#include "json_parser.h"

#include <map>
#include <string>
#include <vector>

struct ApiResult {
    bool ok = false;
    std::string message;   // 失败时给人看的一句话
    JsonValue data;        // 成功时响应里的 data
};

class FlomoApi {
public:
    explicit FlomoApi(std::string token) : token_(std::move(token)) {}

    static ApiResult login(const std::string &email, const std::string &password);

    ApiResult list_page(const std::string &latestSlug, const std::string &latestUpdatedAt);
    ApiResult create_memo(const std::string &content);
    ApiResult update_memo(const std::string &slug, const std::string &content);
    ApiResult delete_memo(const std::string &slug);

    // 返回的 JsonValue 里可能直接是 memo,也可能包在 memo/data 里(创建接口就是这样)。
    static Memo memo_from_result(const ApiResult &r);

private:
    ApiResult request(const std::string &method, const std::string &path,
                      const std::map<std::string, std::string> &params);

    std::string token_;
};

// 纯函数,协议层面的格式转换,与网络无关。
std::string html_to_text(const std::string &html);
std::string text_to_html(const std::string &text);
std::vector<std::string> extract_tags(const std::string &text);
Memo memo_from_json(const JsonValue &v);
