// MCP 接入点客户端:常连 + 指数退避重连,收到 JSON-RPC 就分发,答完接着挂。
//
// 协议细节都在 mcp.h 顶上那段注释里。这里只强调一个**已经踩过的坑**:云侧发来的第一条
// initialize 用的是 `"id":0`。判断「这是不是通知」必须看有没有 id 这个成员
// (JsonValue::has("id")),拿 id 的值去当布尔用会把 id=0 的请求当成通知吞掉 —— 那之后
// 云侧就一直等不到 initialize 的答复,tools/list 也不会来。
#include "mcp.h"

#include "log.h"
#include "store.h"
#include "ws.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <string>
#include <thread>

namespace va {
namespace mcp {
namespace {

std::atomic<bool> g_run {false};
std::thread g_thread;

// 协议版本照 xz-mcp-broker 发的那个回 —— 它 initialize 里写的就是 2024-11-05。
constexpr const char *kProtocolVersion = "2024-11-05";
constexpr const char *kServerName = "TypixDeck";
constexpr const char *kServerVersion = "0.1.0";

constexpr int kPollMs = 250;          // 一次 poll 的上限,也是 stop() 的最坏等待
constexpr int kBackoffMinMs = 1000;
constexpr int kBackoffMaxMs = 60000;
constexpr int kIdleUrlWaitMs = 10000;  // 地址还没配好时的轮询间隔

void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// 睡 ms,但分成小段,好让 stop() 及时收手。
void sleep_interruptible(int ms) {
    for (int done = 0; done < ms && g_run.load(); done += kPollMs) sleep_ms(kPollMs);
}

std::string tools_array_json() {
    JsonValue arr = JsonValue::array();
    for (const Tool &t : tool_table()) {
        JsonValue o = JsonValue::object();
        o.set("name", JsonValue(t.name));
        o.set("description", JsonValue(t.description));
        o.set("inputSchema", JsonValue::parse(t.input_schema));
        arr.pushBack(o);
    }
    return arr.serialize();
}

// 处理一条消息,需要回就把 reply 填好、send 置真。
void handle(const std::string &msg, std::string &reply, bool &send) {
    send = false;
    const JsonValue req = JsonValue::parse(msg);
    if (!req.isObject()) {
        log_msg("MCP:收到一条不是 JSON 对象的消息,丢掉");
        return;
    }
    const std::string method = req["method"].asString();
    if (method.empty()) return;

    // 通知(没有 id 成员)一律不回。**不能用 id 的值判空** —— 见文件头那段。
    const bool notification = !req.has("id");
    // JsonValue 的 Number 序列化对 [-1e9,1e9] 的整数值走 "%.0f",所以 0 原样印成 "0"、
    // 大整数不会变科学计数法;字符串 id 会带转义和引号。原样回同一个 id 就行了。
    const std::string id = req["id"].serialize();

    if (method == "initialize") {
        reply = "{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"result\":{\"protocolVersion\":\"" +
                kProtocolVersion + "\",\"capabilities\":{\"tools\":{}},\"serverInfo\":{\"name\":\"" +
                kServerName + "\",\"version\":\"" + kServerVersion + "\"}}}";
        send = true;
        log_msg("MCP:云侧 initialize 到了,回了 serverInfo");
        return;
    }
    if (method.rfind("notifications/", 0) == 0) return;
    if (notification) return;   // 其它通知也不回

    if (method == "tools/list") {
        reply = "{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"result\":{\"tools\":" +
                tools_array_json() + "}}";
        send = true;
        log_msg("MCP:云侧要工具表,给了 %zu 个", tool_table().size());
        return;
    }

    if (method == "tools/call") {
        const JsonValue &params = req["params"];
        const std::string name = params["name"].asString();
        const Tool *t = find_tool(name);
        if (!t) {
            // 「没这个工具」是协议级错误,按 mcp-protocol.md 那个例子回 -32601。
            reply = "{\"jsonrpc\":\"2.0\",\"id\":" + id +
                    ",\"error\":{\"code\":-32601,\"message\":\"没有这个工具:" + name + "\"}}";
            send = true;
            log_msg("MCP:云侧调了一个不存在的工具:%s", name.c_str());
            return;
        }
        // 工具跑挂了(**找到了**但读不出来之类)不能报 -32601 —— 那等于告诉云侧
        // 「这工具不存在」,它下次就不会再调了。按 MCP 规范走 result.isError。
        const ToolResult tr = t->run(params["arguments"]);
        JsonValue content = JsonValue::array();
        JsonValue part = JsonValue::object();
        part.set("type", JsonValue("text"));
        part.set("text", JsonValue(tr.text));
        content.pushBack(part);
        JsonValue result = JsonValue::object();
        result.set("content", content);
        result.set("isError", JsonValue(tr.is_error));
        reply = "{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"result\":" + result.serialize() + "}";
        send = true;
        log_msg("MCP:云侧调了 %s,回 %zu 字(%s)", name.c_str(), tr.text.size(),
                tr.is_error ? "失败" : "成功");
        return;
    }

    if (method == "ping") {
        reply = "{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"result\":{}}";
        send = true;
        return;
    }

    reply = "{\"jsonrpc\":\"2.0\",\"id\":" + id +
            ",\"error\":{\"code\":-32601,\"message\":\"不支持的方法:" + method + "\"}}";
    send = true;
    log_msg("MCP:云侧发了个不认识的方法:%s", method.c_str());
}

// 连上之后就一直挂在这儿收发。返回时连接已经断了(err 里有原因)。
void serve(WsClient &ws) {
    while (g_run.load()) {
        std::string msg;
        unsigned char op = 0;
        const int r = ws.poll_msg(msg, op, kPollMs);
        if (r < 0) return;
        if (r == 0) continue;       // 只是这一会儿没消息
        if (op != 0x1) continue;    // 只认文本帧,别的(二进制)忽略

        std::string reply;
        bool send = false;
        handle(msg, reply, send);
        if (send && !ws.send_text(reply)) return;
    }
}

void thread_main() {
    int backoff = kBackoffMinMs;
    while (g_run.load()) {
        // 地址每次重连都重读一遍 —— 换个智能体只要改文件再重启服务,不用重启设备。
        const std::string url = config_get("mcp_url");
        if (url.empty()) {
            state_set("mcp", "未配置");
            sleep_interruptible(kIdleUrlWaitMs);
            continue;
        }

        state_set("mcp", "连接中");
        WsClient ws;
        if (!ws.connect_to(url, {})) {
            log_msg("MCP 接入点连不上:%s(下次 %d ms 后重试)", ws.err.c_str(), backoff);
            state_set("mcp", "连不上:" + ws.err);
            sleep_interruptible(backoff);
            backoff = std::min(backoff * 2, kBackoffMaxMs);
            continue;
        }

        log_msg("MCP 接入点已连上");
        state_set("mcp", "已连接");
        backoff = kBackoffMinMs;   // 连上过就重置退避,别让上次的失败拖着下一次
        serve(ws);
        ws.close();

        if (!g_run.load()) break;
        log_msg("MCP 接入点断开:%s(1 秒后重连)", ws.err.c_str());
        state_set("mcp", "断开:" + ws.err);
        sleep_interruptible(1000);
    }
}

}  // namespace

void start() {
    if (g_run.exchange(true)) return;
    g_thread = std::thread(thread_main);
}

void stop() {
    if (!g_run.exchange(false)) return;
    if (g_thread.joinable()) g_thread.join();
}

}  // namespace mcp
}  // namespace va
