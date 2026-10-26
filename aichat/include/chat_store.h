#pragma once

#include <string>
#include <vector>

// 会话记录和 aichat 自己的选项。API key 那几项故意存在 pjournal 的共享设置里
// (~/.pjournal-lvgl/settings/,走 g_settings),这样 pjournal 里已经填过的
// deepseek_key / 小智激活信息在聊天这儿直接就能用,不用重填一遍。

struct ChatMessage {
    std::string role;     // "user" | "assistant" | "system"
    std::string content;
};

// ~/.typix-aichat:只放这个 app 自己的东西(当前选的模型、会话记录)。
std::string chat_state_dir();
std::string chat_state_get(const std::string &key, const std::string &def = "");
void chat_state_set(const std::string &key, const std::string &value);

// 会话记录。(role, content) 全量存成一个 JSON 文件,退出时写、启动时读。
bool chat_session_load(std::vector<ChatMessage> &out);
void chat_session_save(const std::vector<ChatMessage> &msgs);
void chat_session_clear();

// 系统提示词为空就不发 system 消息。
std::string chat_system_prompt();
