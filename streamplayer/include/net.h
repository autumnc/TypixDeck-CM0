#pragma once
#include <atomic>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

using Json = nlohmann::json;

namespace c1 {

// 数据目录:$HOME/.typix-streamplayer(上游的 /storage/apps/... 已废弃)。
std::string data();

std::string read_file(const std::string &path, size_t limit = 1048576);
// 原子写 + 0600。配置与缓存都走它。
void save_private(const std::string &path, const std::string &body);

std::string encode(const std::string &s);                       // URL 编码
std::string origin(const std::string &url);                     // scheme://host:port

struct Response {
    int status = 0;
    std::string body;
    std::vector<std::string> set_cookies;
};

// headers 是 "Key: Value" 形式的整行(与上游 wget --header 一致)。
Response http(const std::string &method, const std::string &url,
              const std::vector<std::string> &headers = {}, const std::string &body = "",
              const std::atomic<bool> *cancel = nullptr);

Json request(const std::string &method, const std::string &url,
             const std::vector<std::string> &headers = {}, const Json &body = nullptr);

void cancel_requests();
void reset_requests(int timeout_ms = 20000);

}  // namespace c1
