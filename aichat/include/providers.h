#pragma once

#include "chat_store.h"

#include <string>
#include <vector>

enum class ProviderKind {
    OpenAiCompat,   // OpenAI 兼容的 /chat/completions
    Xiaozhi,        // 小智 WebSocket
};

struct ModelDef {
    const char *id;           // 设置里存的值
    const char *label;        // 设置页里显示的名字
    const char *desc;
    ProviderKind kind;
    const char *url;          // OpenAiCompat 的完整 endpoint
    const char *api_model;
    const char *key_setting;  // API key 存在 pjournal 共享设置的哪个键
    int max_tokens;
};

const std::vector<ModelDef> &models();
const ModelDef *model_by_id(const std::string &id);
// 当前选中的模型,认不出就退回第一个。
const ModelDef *current_model();

std::string model_api_key(const ModelDef &m);
bool model_ready(const ModelDef &m, std::string &why_not);

std::string json_escape(const std::string &s);
// 把整段对话拼成 OpenAI 兼容的请求体。stream=true 时带 "stream":true。
std::string build_chat_body(const ModelDef &m, const std::vector<ChatMessage> &msgs, bool stream);
std::vector<std::string> chat_headers(const ModelDef &m);
