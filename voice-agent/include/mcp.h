#pragma once

#include "json_parser.h"

#include <string>
#include <vector>

namespace va {

// 小智的「MCP 接入点」客户端。
//
// 这条连接和语音那条是**两条独立的 WebSocket**,协议也不一样:
//   语音  wss://api.tenclass.net/xiaozhi/v1/   —— hello/listen/opus,设备是客户端
//   接入点 wss://api.xiaozhi.me/mcp/?token=…  —— 裸 JSON-RPC 2.0 文本帧,**设备是 server**
//   云侧一个叫 xz-mcp-broker 的 broker 连过来,依次发 initialize →
//   notifications/initialized → tools/list,之后安静挂着,等它想调工具时发 tools/call。
//   (真机探过一遍,顺序就是这样;没有 {type:"mcp"} 那种信封,那是设备走语音 WS 那条
//   路的格式,别搞混。)
//
// token 是**按智能体**签发的 JWT,只能从 xiaozhi.me 控制台取(智能体 → 配置角色 →
// 右下角「MCP 接入点」),所以地址放在 config/mcp_url 里,不写死在代码里。
//
// 常连 + 指数退避重连:小智什么时候想调工具都得找得到我们,中间断一次就永远调不到了。
// 代价是无线电会被定期唤醒 —— 和语音那条「按需连、用完保温 120s」的取舍正好相反,
// 这一条是用户明确要的取舍。
namespace mcp {

// 起后台线程,连 config/mcp_url。地址为空就空转等着(以后 launcher 可以来填)。
void start();
// 停线程。最多等一个 poll 周期(250ms)。
void stop();

// ── 工具表 ──────────────────────────────────────────────────────────────────
// 一次 tools/call 的结果。is_error 走 MCP 的 result.isError(工具找到了但跑失败,比如
// 文件读不出来);「没这个工具」是协议级错误,走 JSON-RPC 的 error,两者别混。
struct ToolResult {
    bool is_error = false;
    std::string text;
};

struct Tool {
    const char *name;
    const char *description;
    const char *input_schema;   // JSON 文本,原样塞进 tools/list
    ToolResult (*run)(const JsonValue &args);
};

const std::vector<Tool> &tool_table();
const Tool *find_tool(const std::string &name);

}  // namespace mcp
}  // namespace va
