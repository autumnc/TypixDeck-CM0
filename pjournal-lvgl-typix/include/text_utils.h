#pragma once

#include <string>

bool utf8_valid(const std::string &s);
int utf8_char_count(const std::string &s);
std::string extract_body(const std::string &content);
// 换行/制表符替换成空格,用于把多行剪贴板内容粘进单行输入框。
std::string flatten_single_line(const std::string &s);
std::string make_journal_text(const std::string &prompt, const std::string &body);
