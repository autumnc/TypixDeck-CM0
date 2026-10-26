#include "chat_store.h"

#include "json_parser.h"
#include "safe_file.h"
#include "settings.h"

#include <cstdio>
#include <mutex>

namespace {

std::mutex g_mu;

std::string session_path() { return chat_state_dir() + "/session.json"; }

}  // namespace

std::string chat_state_dir() { return home_dir() + "/.typix-aichat"; }

std::string chat_state_get(const std::string &key, const std::string &def) {
    std::lock_guard<std::mutex> lk(g_mu);
    std::string v = read_whole_file(chat_state_dir() + "/" + key);
    while(!v.empty() && (v.back() == '\n' || v.back() == '\r')) v.pop_back();
    return v.empty() ? def : v;
}

void chat_state_set(const std::string &key, const std::string &value) {
    std::lock_guard<std::mutex> lk(g_mu);
    ensure_dir_path(chat_state_dir());
    safe_write_file(chat_state_dir() + "/" + key, value);
}

bool chat_session_load(std::vector<ChatMessage> &out) {
    out.clear();
    std::string raw = read_whole_file(session_path());
    if(raw.empty()) return false;
    JsonValue root = JsonValue::parse(raw);
    const JsonValue &arr = root["messages"];
    if(!arr.isArray()) return false;
    for(size_t i = 0; i < arr.size(); ++i) {
        const JsonValue &m = arr[i];
        if(!m.isObject()) continue;
        ChatMessage msg;
        msg.role = m["role"].asString();
        msg.content = m["content"].asString();
        if(msg.role.empty() || (msg.role != "user" && msg.role != "assistant" && msg.role != "system"))
            continue;
        out.push_back(std::move(msg));
    }
    return !out.empty();
}

void chat_session_save(const std::vector<ChatMessage> &msgs) {
    JsonValue arr = JsonValue::array();
    for(const ChatMessage &m : msgs) {
        JsonValue o = JsonValue::object();
        o.set("role", JsonValue(m.role));
        o.set("content", JsonValue(m.content));
        arr.pushBack(o);
    }
    JsonValue root = JsonValue::object();
    root.set("messages", arr);
    std::lock_guard<std::mutex> lk(g_mu);
    ensure_dir_path(chat_state_dir());
    safe_write_file(session_path(), root.serialize());
}

void chat_session_clear() {
    std::lock_guard<std::mutex> lk(g_mu);
    remove(session_path().c_str());
}

std::string chat_system_prompt() { return g_settings.get("ai_system_prompt"); }
