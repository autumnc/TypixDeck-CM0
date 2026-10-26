#pragma once

#include "typix_frame.h"

#include <string>

// typix-voice-agent 的听写协议 + app 侧的瘦客户端。
//
// 线格式就是 typix_frame 那一套(op + 长度前缀字段),op 表在本文件里。和输入法那条路
// 一样,**纯 POSIX**:不碰 glib、不碰 LVGL、不碰 ALSA。录音和百度识别全在常驻进程
// typix-voice-agent 里,app 这边只负责「发 START/STOP、收 TEXT/ERROR」。
//
// daemon 不在(没起 / 挂了)就退化成「没有听写」:voice_begin() 什么都不做,
// voice_active() 恒 false,不崩 —— 和 typix_ime 的降级语义一致。
//
// daemon 侧也 include 本文件:取 op 表,并且像 typix-imed 复用 ImeChannel 那样,
// 直接拿 VoiceChannel 包住一条 accept 来的 fd。
namespace typix_voice_ipc {

using typix_frame::Frame;

// op 从 0x40 起,和 IME 的 0x01..0x0c / 0x80..0x81 错开。两条协议各走各的 socket,
// 本来不会混,但日志和 `socat` 抓包时一眼能分清是谁的。
enum Op : uint8_t {
    // app → daemon
    kOpStart = 0x40,  // 开始录音
    kOpStop = 0x41,   // 松手:收尾 + 识别
    kOpBye = 0x42,    // 主动断开

    // daemon → app
    kOpStatus = 0x80,  // 字段:active, recording, status_text
    kOpText = 0x81,    // 字段:识别结果
    kOpError = 0x82,   // 字段:错误文案
};

// 到 typix-voice-agent 的一条连接。结构照搬 ImeChannel:fd 一旦收发失败就当场关掉
// (self-fencing),要重连就新建一个。
//
// 和 ImeChannel 的差别只有一处:没有 request()。这边是 tick 驱动的轮询收
// (recv(f, 0) 非阻塞),不需要「发一问、等一答」那种同步语义。
class VoiceChannel {
public:
    VoiceChannel() = default;
    // 接管一条已经连好的 fd。daemon 侧 accept() 之后用它;测试里用 socketpair 两端各包一个。
    explicit VoiceChannel(int fd) : _fd(fd) {}
    ~VoiceChannel();

    VoiceChannel(const VoiceChannel &) = delete;
    VoiceChannel &operator=(const VoiceChannel &) = delete;
    VoiceChannel(VoiceChannel &&o) noexcept;
    VoiceChannel &operator=(VoiceChannel &&o) noexcept;

    void adopt(int fd);
    // 连默认路径(见 default_path())。失败返回 false,看 error()。
    bool connect();
    void close();
    bool connected() const { return _fd >= 0; }
    int fd() const { return _fd; }

    bool send(const Frame &f);

    // 收一帧。timeout_ms < 0 = 一直等;>= 0 = 最多等这么久(毫秒)。
    // 返回 false:要么超时(timed_out() 为真,fd 还开着),要么连接断了(fd 已关)。
    bool recv(Frame &f, int timeout_ms);

    bool timed_out() const { return _timed_out; }
    const std::string &error() const { return _error; }

    // $TYPIX_VOICE_SOCK,退到 $HOME/.typix-voice/sock;都取不到返回空串。
    static std::string default_path();

private:
    bool fail(const std::string &why);
    int _fd = -1;
    std::string _in;  // 收缓冲:帧可能被切成任意段到达
    std::string _error;
    bool _timed_out = false;
};

}  // namespace typix_voice_ipc

// ── app 侧 API ──────────────────────────────────────────────────────────────
//
// 名字和签名和以前那份 voice_input.h **逐字一样**,所以 pjournal / aichat 的调用点
// 一行都不用改(那边只是从 `#include "voice_input.h"` 换成这个头)。
//
// 全部只允许在主线程(LVGL 那条)上调 —— 以前那套要加锁是因为录音跑在自己的线程上,
// 现在重活都在 daemon 里,这边就是一个单线程的状态镜像。

// 空格长按成立:请 daemon 开录。已经在录就忽略。
void voice_begin();
// 松手:请 daemon 收尾识别。结果随后从 voice_pop_text / voice_pop_error 取。
void voice_end();
// 录音中或者识别中,或者还有结果没取走。
bool voice_active();

std::string voice_status_text();        // 占用状态栏时该显示的文案
bool voice_pop_text(std::string &out);  // 取一条识别结果
bool voice_pop_error(std::string &out); // 取一条错误文案
