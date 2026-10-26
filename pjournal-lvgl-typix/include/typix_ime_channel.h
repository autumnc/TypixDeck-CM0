#pragma once

#include "typix_ime_proto.h"

#include <functional>
#include <string>

// 到 typix-imed 的一条连接。纯 POSIX,不碰 glib 也不碰 LVGL,宿主机可测。
//
// fd 一旦收发失败就当场关掉(self-fencing):失败的连接没有补救价值,留着只会让上层
// 以为还连着。要重连就新建一个 —— 客户端那层就是这么做的。
namespace typix_ime_ipc {

class ImeChannel {
public:
    ImeChannel() = default;
    // 接管一条已经连好的 fd。daemon 侧 accept() 之后用它;测试里用 socketpair 两端各包一个。
    explicit ImeChannel(int fd) : _fd(fd) {}
    ~ImeChannel();

    ImeChannel(const ImeChannel &) = delete;
    ImeChannel &operator=(const ImeChannel &) = delete;
    ImeChannel(ImeChannel &&o) noexcept;
    ImeChannel &operator=(ImeChannel &&o) noexcept;

    void adopt(int fd);
    // 连默认路径(见 default_path())。失败返回 false,看 error()。
    bool connect();
    void close();
    bool connected() const { return _fd >= 0; }
    int fd() const { return _fd; }

    bool send(const Frame &f);

    // 收一帧。timeout_ms < 0 = 一直等;>= 0 = 最多等这么久(毫秒)。
    // 返回 false:要么超时(timed_out() 为真,fail 之前 fd 还开着),要么连接断了(fd 已关)。
    bool recv(Frame &f, int timeout_ms);

    // 一问一答:发 req,然后一直读到 op == want 的应答为止。路上收到的 kOpPush 交给
    // on_push(可以为空),不影响等待。
    //
    // 注意和 recv() 的区别:这里整体超时(或者收发失败)都会**关掉连接**。超时之后再等
    // 下去没有意义 —— 对端随时可能把那条迟到的应答补上来,然后被下一次请求当成自己的
    // 答复读走,状态就串了。上层要重连就新建一个。
    bool request(const Frame &req, uint8_t want, Frame &resp,
                 const std::function<void(const Frame &)> &on_push, int timeout_ms);

    bool timed_out() const { return _timed_out; }
    const std::string &error() const { return _error; }

    // $TYPIX_IME_SOCK,退到 $HOME/.typix-ime/sock;都取不到返回空串。
    static std::string default_path();

private:
    bool fail(const std::string &why);
    int _fd = -1;
    std::string _in;  // 收缓冲:帧可能被切成任意段到达
    std::string _error;
    bool _timed_out = false;
};

}  // namespace typix_ime_ipc
