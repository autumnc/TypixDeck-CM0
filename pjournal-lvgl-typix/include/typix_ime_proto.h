#pragma once

#include "typix_frame.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// typix-imed 的线协议。帧的格式(op + 字段的切法、那几个上限、十进制文本)在
// typix_frame.h 里,typix-voice-agent 的听写协议用同一份;这里只有 IME 自己的 op 表、
// ImeState,以及「op 认不认」这一个额外判据。纯字节,不依赖 glib / LVGL / POSIX,
// 宿主机可测。
namespace typix_ime_ipc {

// 通用帧的那套直接转出去,IME 这边的调用点(和以前)一行不用改。
using typix_frame::bool_text;
using typix_frame::encode;
using typix_frame::Frame;
using typix_frame::kMaxFieldBytes;
using typix_frame::kMaxFields;
using typix_frame::kMaxFrameBytes;
using typix_frame::make_frame;
using typix_frame::text_to_bool;
using typix_frame::text_to_long;
using typix_frame::to_text;

enum Op : uint8_t {
    // 客户端 → daemon
    kOpHello = 0x01,  // 字段 0 = 程序名,daemon 日志里用
    kOpKey = 0x02,    // 字段 0 = 按键的十进制值(和控制台通路同一个编码)
    kOpSetActive = 0x03,
    kOpToggle = 0x04,
    kOpToggleFullwidth = 0x05,
    kOpToggleTrad = 0x06,
    kOpToggleEnglish = 0x07,
    kOpSwitchSchema = 0x08,
    kOpPageUp = 0x09,
    kOpPageDown = 0x0a,
    kOpGetState = 0x0b,
    kOpBye = 0x0c,
    // daemon → 客户端
    kOpState = 0x80,  // 某个请求的应答
    kOpPush = 0x81,   // 主动推送:两次请求之间状态自己变了(掉线/重连/信号)
};

const char *op_name(uint8_t op);  // 未知 op 返回 "?"
bool op_known(uint8_t op);

// 比通用 decode 多一条:op 不认就直接判协议错(-1),不等凑齐。和以前的行为一致 ——
// 未知 op 的帧后面接什么都不该被当成合法流继续读下去。
long decode(const char *buf, size_t len, Frame &frame);

// 客户端要长期镜像的那份状态。daemon 每次应答和每次推送都整份带过来,所以客户端不需要
// 自己维护增量 —— 收到就是真相。
struct ImeState {
    bool consumed = false;  // 只有 KEY 的应答有意义:这个键被输入法吃了吗
    std::string commit;     // 只有 KEY 的应答可能有值得上屏的串
    bool connected = false;
    bool active = false;
    bool fullwidth = false;
    bool trad = false;
    bool english = false;
    int highlight = -1;
    int page = 1;
    bool has_next = false;
    std::string schema;  // 方案的显示名(雾凇拼音);拿不到是空串
    std::string preedit;
    std::vector<std::string> candidates;
};

// 字段顺序固定为 12 个定长 + 任意多个候选,两边都按这个下标取,不加名字省字节。
// 改这里就必须同时改 frame_state()。
constexpr size_t kStateFixedFields = 12;

Frame state_frame(const ImeState &s, uint8_t op);
// op 不是 kOpState/kOpPush、或者字段数不够都返回 false。
bool frame_state(const Frame &f, ImeState &out);

}  // namespace typix_ime_ipc
