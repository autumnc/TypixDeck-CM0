#pragma once

#include <cstdint>
#include <string>

// 当前用户家目录。~/Music、~/.netease-music 都从这里接出去,不写死 /root ——
// 那只有 root 进得去,换个用户跑就全线失效。
std::string home_dir();

// 秒 → "mm:ss"。负数或 0 给 "00:00"。
std::string format_duration(int seconds);

// 评论时间戳(epoch 毫秒)→ "YYYY-MM-DD HH:MM" 本地时间。0 或负数给空串
// —— 接口没带时间时那一栏就不画。
std::string format_time_ms(int64_t ms);

// 字节 → "12.3 MB" / "840 KB"。
std::string format_size(long long bytes);

// 按 UTF-8 字符(不是字节)截到 n 个字符,超出补 "…"。
std::string utf8_truncate(const std::string &text, size_t chars);

// 删掉最后一个 UTF-8 字符。空串是空操作 —— 退格键最容易按过头。
void utf8_pop_back(std::string &text);
