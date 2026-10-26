#pragma once

#include <string>
#include <vector>

// OpenSSL 的不透明类型。这里只用到指针,前向声明就够了,免得每个 include 这台
// 头文件的地方都得先把 openssl/ssl.h 找出来。
typedef struct ssl_ctx_st SSL_CTX;
typedef struct ssl_st SSL;

namespace va {

// WebSocket over TLS 客户端。
//
// 这份是从 aichat 的 src/xiaozhi.cpp 里原样搬过来的(那段代码在匿名 namespace 里,
// 跨不了工程)。没有去抽成两边共用的一份:aichat 眼下不在这次改动的范围里,动它
// 风险大于收益。搬过来时只做了删减,逻辑一行没改 —— 分片拼装、ping/pong、
// Sec-WebSocket-Accept 校验都还在。
struct WsClient {
    int fd = -1;
    SSL_CTX *ctx = nullptr;
    SSL *ssl = nullptr;
    std::string rx;
    std::string err;
    bool open = false;

    ~WsClient() { close(); }
    WsClient() = default;
    WsClient(const WsClient &) = delete;
    WsClient &operator=(const WsClient &) = delete;

    void close();

    // url 收 ws:// wss:// http:// https://(后两个按 websocket 处理)。extra 是额外的
    // 握手头,每条 "Name: value"。
    bool connect_to(const std::string &url, const std::vector<std::string> &extra);

    bool send_text(const std::string &s);
    bool send_binary(const std::string &s);
    bool send_ping();

    // 收一条完整消息。1=有消息 0=这段时间内没有 -1=连接断了(err 里有原因)。
    // opcode 出参:0x1=文本 0x2=二进制。
    int poll_msg(std::string &msg, unsigned char &opcode, int timeout_ms);

private:
    std::string frag;
    unsigned char frag_op = 0;
    bool in_frag = false;

    int raw_read(char *buf, size_t n);
    // false = 有东西发不出去(err 里有原因)。静默丢掉写失败会让上层表现成「服务器
    // 不理我」——握手请求没发出去时尤其难查,所以这里一定如实报。
    bool raw_write(const char *buf, size_t n);
    bool flush(int timeout_ms);
    bool send_frame(unsigned char opcode, const std::string &payload);
    int take_frame(unsigned char &opcode, bool &fin, std::string &payload);
    // rx 里是不是已经躺着一整帧(只看头,不消耗)。flush 靠它判断「够了没」。
    bool frame_ready() const;
    // 把 rx 里的帧取出来,顺带处理 ping/pong/分片/关闭。1=拿到消息 0=rx 里还没整帧
    // -1=连接完了(err 里有原因)。不碰 socket —— 那是 flush 的事。
    int take_ready(std::string &msg, unsigned char &opcode);
};

}  // namespace va
