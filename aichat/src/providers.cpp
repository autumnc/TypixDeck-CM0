#include "providers.h"

#include "settings.h"

#include <cstdio>

namespace {

// 模型名以各家官方文档为准,别用旧别名:DeepSeek 的 deepseek-chat/reasoner 已于
// 2026-07-24 下线;通义千问的 qwen-turbo/plus/max/long 也退出了推荐列表,其中
// qwen3-max、qwen-long-* 排在 2026-10-10 的下线名单里。
//
// 百炼(DashScope)那边 dashscope.aliyuncs.com 已被官方划为 legacy 共享域名,
// 但明说「当前可继续使用」,所以先留着;要迁的话是 workspace 专属域名
// https://{WorkspaceId}.{region}.maas.aliyuncs.com/compatible-mode/v1,只是 URL
// 里要塞业务空间 ID,不适合做成能直接填的固定配置。
const std::vector<ModelDef> k_models = {
    {"deepseek-flash", "DeepSeek Flash", "深度求索,快速通用,支持长上下文",
     ProviderKind::OpenAiCompat, "https://api.deepseek.com/chat/completions", "deepseek-flash",
     "deepseek_key", 4096},
    {"deepseek-v4-pro", "DeepSeek V4 Pro", "推理增强,超长上下文", ProviderKind::OpenAiCompat,
     "https://api.deepseek.com/chat/completions", "deepseek-v4-pro", "deepseek_key", 8192},
    {"qwen-flash", "通义千问 Flash", "轻量版,响应快", ProviderKind::OpenAiCompat,
     "https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions", "qwen3.8-flash",
     "qwen_key", 4096},
    {"qwen-plus", "通义千问 Plus", "增强版,复杂任务和长文本", ProviderKind::OpenAiCompat,
     "https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions", "qwen3.7-plus",
     "qwen_key", 6000},
    {"qwen-max", "通义千问 Max", "最强版,能力最好", ProviderKind::OpenAiCompat,
     "https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions", "qwen3.8-max",
     "qwen_key", 8000},
    {"xiaozhi", "小智", "xiaozhi.me 的语音助手,需先激活设备", ProviderKind::Xiaozhi, "", "",
     nullptr, 0},
};

}  // namespace

const std::vector<ModelDef> &models() { return k_models; }

const ModelDef *model_by_id(const std::string &id) {
    for(const ModelDef &m : k_models)
        if(id == m.id) return &m;
    return nullptr;
}

const ModelDef *current_model() {
    const ModelDef *m = model_by_id(chat_state_get("model", k_models[0].id));
    return m ? m : &k_models[0];
}

std::string model_api_key(const ModelDef &m) {
    if(!m.key_setting) return std::string();
    std::string k = g_settings.get(m.key_setting);
    // 粘贴进来的 key 常带首尾空白,curl 会把它们原样发出去,先掐掉。
    size_t b = k.find_first_not_of(" \t\r\n");
    if(b == std::string::npos) return std::string();
    size_t e = k.find_last_not_of(" \t\r\n");
    return k.substr(b, e - b + 1);
}

bool model_ready(const ModelDef &m, std::string &why_not) {
    if(m.kind == ProviderKind::Xiaozhi) {
        why_not.clear();
        return true;   // 激活状态由 WebSocket 那层自己报
    }
    if(model_api_key(m).empty()) {
        why_not = std::string("还没填 ") + m.label + " 的 API Key";
        return false;
    }
    why_not.clear();
    return true;
}

std::string json_escape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 16);
    for(unsigned char c : s) {
        switch(c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            default:
                if(c < 0x20) {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += (char)c;   // UTF-8 原样透传
                }
        }
    }
    return out;
}

std::string build_chat_body(const ModelDef &m, const std::vector<ChatMessage> &msgs, bool stream) {
    std::string body = "{\"model\":\"" + json_escape(m.api_model ? m.api_model : "") + "\",";
    body += "\"messages\":[";

    bool first = true;
    const std::string sys = chat_system_prompt();
    if(!sys.empty()) {
        body += "{\"role\":\"system\",\"content\":\"" + json_escape(sys) + "\"}";
        first = false;
    }
    for(const ChatMessage &msg : msgs) {
        if(!first) body += ",";
        first = false;
        body += "{\"role\":\"" + json_escape(msg.role) + "\",\"content\":\"" +
                json_escape(msg.content) + "\"}";
    }
    body += "],\"temperature\":0.7";
    if(m.max_tokens > 0) body += ",\"max_tokens\":" + std::to_string(m.max_tokens);
    body += stream ? ",\"stream\":true}" : ",\"stream\":false}";
    return body;
}

std::vector<std::string> chat_headers(const ModelDef &m) {
    std::vector<std::string> h;
    h.push_back("Authorization: Bearer " + model_api_key(m));
    h.push_back("Accept: text/event-stream");
    return h;
}
