#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// 长度前缀帧的通用编解码。typix-imed 的输入法协议和 typix-voice-agent 的听写协议共用
// 这一份 —— 线格式一模一样,没有道理各写一遍。
//
// 名字上有一处不对称,是有原因的:通用的解码器叫 decode_frame 而不是 decode。IME 那边
// 有个同签名、只多一步 op 校验的 decode(见 typix_ime_proto.h),而 Frame 就在本命名空间
// 里 —— 只要这里也叫 decode,调用点一句不带限定的 `decode(buf, len, f)` 就会同时被普通
// 查找(找到 IME 那个)和 ADL(找到这个)选中,两条一样好,直接歧义报错。换个名字是唯一
// 不用 namespace 戏法、也不用改 IME 那边任何一行调用点的解法。
//
//   u8  op
//   u32 nfields                    (小端)
//   nfields × ( u32 len + len 字节 ) (len 小端)
//
// 不变量:一帧就是这 5 字节头加上后面那些字段,没有别的。解码器只按这个切;畸形长度
// 一律判协议错,免得对端一个坏长度就让我们去申请几 GB。
//
// 字段是裸字节,但协议约定里放数字和布尔的那些用十进制文本("1"/"0"/"-1"),这样
// `socat - UNIX-CONNECT:…` 抓下来能直接读。
//
// 这里**不认 op**:op 表是各协议自己的事(见 typix_ime_proto.h / typix_voice.h)。
// 收方拿到 Frame 之后自己判这个 op 认不认;不认就断开那条连接。
namespace typix_frame {

// 单帧、单字段、字段数的上限。挡住畸形长度,也给收缓冲一个界。
constexpr uint32_t kMaxFrameBytes = 1u << 20;  // 1 MiB
constexpr uint32_t kMaxFieldBytes = 1u << 18;  // 256 KiB
constexpr uint32_t kMaxFields = 4096;

struct Frame {
    uint8_t op = 0;
    std::vector<std::string> fields;
};

// 把 f 接到 out 后面(out 允许已有内容,方便攒一整个发送缓冲)。
void encode(const Frame &f, std::string &out);
std::string encode(const Frame &f);

// 从 buf 开头解一帧。返回:
//   >0  消耗的字节数,frame 有效
//    0  buf 里的字节还不构成一整帧,等更多数据(此时 frame 是残的,调用方别用)
//   -1  协议错(长度越界),调用方应当断开这条连接
// 只读 buf;调用方按返回值自己把前 n 字节丢掉。
long decode_frame(const char *buf, size_t len, Frame &frame);

// 便捷构造:op + 若干字段。
Frame make_frame(uint8_t op, std::vector<std::string> fields = {});

// 十进制文本编解码。text_to_long 要求整个串正好是一个数(前导空白由 strtol 吃掉),
// 空串、非数字、尾部有多余字符都返回 fallback。
std::string to_text(long v);
long text_to_long(const std::string &s, long fallback);
std::string bool_text(bool b);
bool text_to_bool(const std::string &s);

}  // namespace typix_frame
