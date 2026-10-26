#include "ws.h"

#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string base64(const unsigned char *data, size_t len) {
    int n = 4 * (int)((len + 2) / 3) + 1;
    std::string out((size_t)n, '\0');
    int written = EVP_EncodeBlock((unsigned char *)&out[0], data, (int)len);
    out.resize(written > 0 ? (size_t)written : 0);
    return out;
}

std::string sha1_b64(const std::string &s) {
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int mdlen = 0;
    if(EVP_Digest(s.data(), s.size(), md, &mdlen, EVP_sha1(), nullptr) != 1) return std::string();
    return base64(md, mdlen);
}

}  // namespace

namespace va {

void WsClient::close() {
    open = false;
    if(ssl) {
        SSL_shutdown(ssl);
        SSL_free(ssl);
        ssl = nullptr;
    }
    if(ctx) {
        SSL_CTX_free(ctx);
        ctx = nullptr;
    }
    if(fd >= 0) {
        ::close(fd);
        fd = -1;
    }
    rx.clear();
    frag.clear();
    in_frag = false;
}

int WsClient::raw_read(char *buf, size_t n) {
    if(ssl) return SSL_read(ssl, buf, (int)n);
    return (int)::read(fd, buf, n);
}

bool WsClient::raw_write(const char *buf, size_t n) {
    size_t sent = 0;
    while(sent < n) {
        if(ssl) {
            int w = SSL_write(ssl, buf + sent, (int)(n - sent));
            if(w > 0) {
                sent += (size_t)w;
                continue;
            }
            int e = SSL_get_error(ssl, w);
            if(e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) {
                // 直接 continue 是空转,但 socket 是可写的,通常下一次就过了。真要
                // 卡住的话 poll 一下比烧 CPU 强。
                pollfd pf {fd, (short)(e == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT), 0};
                ::poll(&pf, 1, 200);
                continue;
            }
            unsigned long ec = ERR_get_error();
            char ebuf[128] = {0};
            if(ec) ERR_error_string_n(ec, ebuf, sizeof(ebuf));
            err = std::string("TLS 写失败: ") + (ebuf[0] ? ebuf : "未知");
            return false;
        }
        ssize_t w = ::write(fd, buf + sent, n - sent);
        if(w > 0) {
            sent += (size_t)w;
            continue;
        }
        if(w < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        err = std::string("写失败: ") + strerror(errno);
        return false;
    }
    return true;
}

// 把内核/SSL 里已到的字节搬进 rx。超时不算错(返回 true)。
bool WsClient::flush(int timeout_ms) {
    int64_t deadline = now_ms() + timeout_ms;
    for(;;) {
        // 已经攒够一整帧就立刻回去,不再把 socket 读到「静下来」为止 —— poll_msg 顶
        // 上那段注释解释了为什么这一条早退是必须的。少了它,每秒能处理的帧数就被钉在
        // 1/timeout 上,下行语音完全跟不上(实测 0.30x 实时,声音一直饿着)。
        //
        // 只在握手**之后**早退:握手时 rx 里装的是 HTTP 响应头,照帧头去解可能「碰巧
        // 凑成一整帧」,那样这个函数会立刻返回、外层 `now_ms() < deadline` 的循环就变成
        // 空转烧 CPU。open 为真正好就是「握手完了」。
        if(open && frame_ready()) return true;
        // SSL 可能已经把数据读进自己的缓冲,这时 fd 上是不可读的,先问 SSL_pending
        if(!ssl || SSL_pending(ssl) == 0) {
            int64_t remain = deadline - now_ms();
            if(remain <= 0) return true;
            pollfd pf {fd, POLLIN, 0};
            int r = ::poll(&pf, 1, (int)remain);
            if(r < 0 && errno == EINTR) continue;
            if(r <= 0) return true;
        }
        char buf[8192];
        int n = raw_read(buf, sizeof(buf));
        if(n > 0) {
            rx.append(buf, (size_t)n);
            continue;
        }
        if(n == 0) return false;
        if(ssl) {
            int e = SSL_get_error(ssl, n);
            if(e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) continue;
        } else if(errno == EAGAIN || errno == EINTR) {
            continue;
        }
        return false;
    }
}

bool WsClient::send_frame(unsigned char opcode, const std::string &payload) {
    std::string f;
    f.push_back((char)(0x80 | opcode));
    size_t n = payload.size();
    if(n < 126) {
        f.push_back((char)(0x80 | (unsigned char)n));
    } else if(n <= 0xFFFF) {
        f.push_back((char)(0x80 | 126));
        f.push_back((char)((n >> 8) & 0xFF));
        f.push_back((char)(n & 0xFF));
    } else {
        f.push_back((char)(0x80 | 127));
        for(int i = 7; i >= 0; --i) f.push_back((char)((n >> (8 * i)) & 0xFF));
    }
    unsigned char mask[4];
    if(RAND_bytes(mask, 4) != 1) memset(mask, 0x5A, 4);
    f.append((char *)mask, 4);
    size_t base = f.size();
    f.resize(base + n);
    for(size_t i = 0; i < n; ++i) f[base + i] = (char)((unsigned char)payload[i] ^ mask[i & 3]);
    return raw_write(f.data(), f.size());
}

bool WsClient::send_text(const std::string &s) { return send_frame(0x1, s); }
bool WsClient::send_binary(const std::string &s) { return send_frame(0x2, s); }
bool WsClient::send_ping() { return send_frame(0x9, std::string()); }

// 从 rx 里取一帧。1=取到,0=还不够,-1=协议错。
int WsClient::take_frame(unsigned char &opcode, bool &fin, std::string &payload) {
    if(rx.size() < 2) return 0;
    const unsigned char *p = (const unsigned char *)rx.data();
    fin = (p[0] & 0x80) != 0;
    opcode = (unsigned char)(p[0] & 0x0F);
    bool masked = (p[1] & 0x80) != 0;
    uint64_t len = p[1] & 0x7F;
    size_t off = 2;
    if(len == 126) {
        if(rx.size() < off + 2) return 0;
        len = ((uint64_t)p[off] << 8) | p[off + 1];
        off += 2;
    } else if(len == 127) {
        if(rx.size() < off + 8) return 0;
        len = 0;
        for(int i = 0; i < 8; ++i) len = (len << 8) | p[off + i];
        off += 8;
    }
    if(len > 8u * 1024 * 1024) {
        err = "帧过大";
        return -1;
    }
    unsigned char mask[4] = {0, 0, 0, 0};
    if(masked) {
        if(rx.size() < off + 4) return 0;
        memcpy(mask, p + off, 4);
        off += 4;
    }
    if(rx.size() < off + len) return 0;
    payload.assign(rx, off, (size_t)len);
    if(masked)
        for(size_t i = 0; i < payload.size(); ++i)
            payload[i] = (char)((unsigned char)payload[i] ^ mask[i & 3]);
    rx.erase(0, off + (size_t)len);
    return 1;
}

// rx 里是不是已经躺着一整帧(只看头,不消耗)。头和 take_frame 用同一套长度规则。
bool WsClient::frame_ready() const {
    if(rx.size() < 2) return false;
    const unsigned char *p = (const unsigned char *)rx.data();
    size_t off = 2;
    uint64_t len = p[1] & 0x7F;
    if(len == 126) {
        if(rx.size() < off + 2) return false;
        len = ((uint64_t)p[off] << 8) | p[off + 1];
        off += 2;
    } else if(len == 127) {
        if(rx.size() < off + 8) return false;
        len = 0;
        for(int i = 0; i < 8; ++i) len = (len << 8) | p[off + i];
        off += 8;
    }
    if(p[1] & 0x80) off += 4;  // 掩码键(服务端下行不带,照规范还是要认)
    return rx.size() >= off + (size_t)len;
}

// 从 rx 里取一条完整的消息,顺带把 ping/pong/分片/close 处理掉。只碰 rx,不碰 socket。
// 1=拿到消息 0=rx 里还不够一整帧 -1=连接完了。
int WsClient::take_ready(std::string &msg, unsigned char &opcode) {
    for(;;) {
        unsigned char op = 0;
        bool fin = false;
        std::string payload;
        int r = take_frame(op, fin, payload);
        if(r == 0) return 0;
        if(r < 0) {
            close();
            return -1;
        }
        if(op == 0x8) {  // close
            // 关闭帧的正文是 2 字节状态码 + 原因文本 —— 服务器为什么掐连接就写在这儿。
            // 丢掉它只剩一句没有任何信息量的「对端关闭」,排查时等于没线索。
            err = "对端关闭";
            if(payload.size() >= 2) {
                const unsigned code =
                    (((unsigned)payload[0] & 0xFF) << 8) | ((unsigned)payload[1] & 0xFF);
                char b[32];
                snprintf(b, sizeof b, "(码 %u)", code);
                err += b;
                if(payload.size() > 2) err += " " + payload.substr(2);
            }
            close();
            return -1;
        }
        if(op == 0x9) {  // ping
            send_frame(0xA, payload);
            continue;
        }
        if(op == 0xA) continue;  // pong

        if(op == 0x0) {  // continuation
            if(!in_frag) continue;
            frag += payload;
            if(!fin) continue;
            msg = frag;
            opcode = frag_op;
            frag.clear();
            in_frag = false;
            return 1;
        }
        if(!fin) {
            in_frag = true;
            frag_op = op;
            frag = payload;
            continue;
        }
        msg = payload;
        opcode = op;
        return 1;
    }
}

// 收一条完整消息。1=有消息,0=没有,-1=连接断了。
//
// **先把 rx 里攒着的帧交出去,再去碰 socket。** flush 的语义是「读到 socket 静下来
// 为止」的读前预取,不加这一层的话每收一帧都要陪着它把 timeout 等满 —— 吞吐被钉在
// 1/timeout_ms 上。下行语音 60ms 一帧,于是松手后 30 秒只放出来 8.3 秒的音频,声卡
// 中间一直在饿,听起来就是断断续续(2026-09-26 真机日志量出来的)。
int WsClient::poll_msg(std::string &msg, unsigned char &opcode, int timeout_ms) {
    if(!open) return -1;
    msg.clear();

    const int64_t deadline = now_ms() + timeout_ms;
    for(;;) {
        const int r = take_ready(msg, opcode);
        if(r != 0) return r;
        const int64_t remain = deadline - now_ms();
        if(remain <= 0) return 0;
        if(!flush((int)remain)) {
            err = "连接被关闭";
            close();
            return -1;
        }
    }
}

bool WsClient::connect_to(const std::string &url, const std::vector<std::string> &extra) {
    close();
    err.clear();

    bool tls = false;
    std::string rest = url;
    if(rest.rfind("wss://", 0) == 0) {
        tls = true;
        rest = rest.substr(6);
    } else if(rest.rfind("ws://", 0) == 0) {
        rest = rest.substr(5);
    } else if(rest.rfind("http://", 0) == 0) {
        rest = rest.substr(7);
    } else if(rest.rfind("https://", 0) == 0) {
        tls = true;
        rest = rest.substr(8);
    }
    std::string host_port = rest, path = "/";
    size_t slash = rest.find('/');
    if(slash != std::string::npos) {
        host_port = rest.substr(0, slash);
        path = rest.substr(slash);
    }
    std::string host = host_port, port = tls ? "443" : "80";
    size_t colon = host_port.rfind(':');
    if(colon != std::string::npos) {
        host = host_port.substr(0, colon);
        port = host_port.substr(colon + 1);
    }
    if(host.empty()) {
        err = "ws 地址不合法";
        return false;
    }

    addrinfo hints {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo *res = nullptr;
    if(getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0 || !res) {
        err = "解析不了 " + host;
        return false;
    }
    int fd2 = -1;
    for(addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd2 = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if(fd2 < 0) continue;
        if(::connect(fd2, ai->ai_addr, ai->ai_addrlen) == 0) break;
        ::close(fd2);
        fd2 = -1;
    }
    freeaddrinfo(res);
    if(fd2 < 0) {
        err = "连不上 " + host + ":" + port;
        return false;
    }
    fd = fd2;
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    int fl = fcntl(fd, F_GETFL, 0);
    if(fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);

    if(tls) {
        ctx = SSL_CTX_new(TLS_client_method());
        if(!ctx) {
            err = "TLS 上下文创建失败";
            close();
            return false;
        }
        SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
        SSL_CTX_set_default_verify_paths(ctx);
        SSL_CTX_load_verify_locations(ctx, "/etc/ssl/certs/ca-certificates.crt", nullptr);
        ssl = SSL_new(ctx);
        if(!ssl) {
            err = "TLS 会话创建失败";
            close();
            return false;
        }
        SSL_set_fd(ssl, fd);
        SSL_set_tlsext_host_name(ssl, host.c_str());
        SSL_set_verify(ssl, SSL_VERIFY_PEER, nullptr);
        for(;;) {
            int r = SSL_connect(ssl);
            if(r == 1) break;
            int e = SSL_get_error(ssl, r);
            if(e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) {
                pollfd pf {fd, (short)(e == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT), 0};
                if(::poll(&pf, 1, 10000) <= 0) {
                    err = "TLS 握手超时";
                    close();
                    return false;
                }
                continue;
            }
            unsigned long ec = ERR_get_error();
            char ebuf[128] = {0};
            if(ec) ERR_error_string_n(ec, ebuf, sizeof(ebuf));
            long vr = SSL_get_verify_result(ssl);
            err = std::string("TLS 握手失败: ") + (ebuf[0] ? ebuf : "未知");
            if(vr != X509_V_OK) err += " (证书校验未通过)";
            close();
            return false;
        }
    }

    // 握手
    unsigned char nonce[16];
    if(RAND_bytes(nonce, sizeof(nonce)) != 1) {
        err = "随机数失败";
        close();
        return false;
    }
    const std::string key = base64(nonce, sizeof(nonce));
    std::string req = "GET " + path + " HTTP/1.1\r\n";
    req += "Host: " + host + (port == "443" || port == "80" ? "" : ":" + port) + "\r\n";
    req += "Upgrade: websocket\r\n";
    req += "Connection: Upgrade\r\n";
    req += "Sec-WebSocket-Key: " + key + "\r\n";
    req += "Sec-WebSocket-Version: 13\r\n";
    for(const std::string &h : extra) req += h + "\r\n";
    req += "\r\n";
    if(!raw_write(req.data(), req.size())) {
        err = "握手请求发不出去(" + err + ")";
        close();
        return false;
    }

    // 读响应头。
    //
    // **必须一小段一小段地等,不能一次 flush(剩余全部时间)。** flush 的语义是「把
    // timeout 内到的字节都读进来,超时不算错」,所以给它整个 15 秒的话,服务器的响应
    // 哪怕 50ms 就到了,它也会在那儿守到 15 秒满才回来 —— 而外层 `now_ms() < deadline`
    // 这时候已经为假,于是明明 rx 里躺着一份完整的 101,却报「握手响应超时」。小智这
    // 台服务器正是发完 101 就不说话了(等我们发 hello),所以每次都必然踩中。
    int64_t deadline = now_ms() + 15000;
    size_t hdr_end = std::string::npos;
    while(now_ms() < deadline) {
        hdr_end = rx.find("\r\n\r\n");
        if(hdr_end != std::string::npos) break;
        if(!flush(200)) {
            err = "握手时连接断开";
            close();
            return false;
        }
    }
    hdr_end = rx.find("\r\n\r\n");
    if(hdr_end == std::string::npos) {
        err = "握手响应超时";
        close();
        return false;
    }
    std::string head = rx.substr(0, hdr_end);
    rx.erase(0, hdr_end + 4);
    if(head.rfind("HTTP/1.1 101", 0) != 0 && head.rfind("HTTP/1.0 101", 0) != 0) {
        size_t nl = head.find("\r\n");
        err = "握手被拒: " + head.substr(0, nl == std::string::npos ? 60 : nl);
        close();
        return false;
    }
    // 校验 Accept(和 RFC 算出来的比一比,防中间人换了 key 也不自知)
    std::string expect = sha1_b64(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
    std::string lower = head;
    for(char &c : lower) c = (char)tolower((unsigned char)c);
    size_t ap = lower.find("sec-websocket-accept:");
    if(ap != std::string::npos && !expect.empty()) {
        size_t vs = ap + 21, ve = head.find("\r\n", vs);
        std::string got = head.substr(vs, ve == std::string::npos ? std::string::npos : ve - vs);
        size_t b = got.find_first_not_of(" \t");
        got = b == std::string::npos ? std::string() : got.substr(b);
        while(!got.empty() && (got.back() == ' ' || got.back() == '\t')) got.pop_back();
        if(got != expect) {
            err = "Sec-WebSocket-Accept 不匹配";
            close();
            return false;
        }
    }
    open = true;
    return true;
}

}  // namespace va
