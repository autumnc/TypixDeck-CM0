#include "xiaozhi.h"

#include "chat_http.h"
#include "json_parser.h"
#include "providers.h"
#include "safe_file.h"
#include "settings.h"

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>

#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

#include <atomic>
#include <mutex>
#include <queue>
#include <string>
#include <vector>

namespace {

int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

// ── 设备身份 ────────────────────────────────────────────────────────────────

std::string mac_address() {
    const std::string iface = g_settings.wlan_interface();
    std::string path = "/sys/class/net/" + iface + "/address";
    std::string v = read_whole_file(path);
    if(v.empty()) {
        // 万一 wlan 名字变了,退到第一个不是 lo 的网卡
        for(const char *name : {"wlan0", "eth0"}) {
            v = read_whole_file(std::string("/sys/class/net/") + name + "/address");
            if(!v.empty()) break;
        }
    }
    while(!v.empty() && (v.back() == '\n' || v.back() == '\r')) v.pop_back();
    size_t b = v.find_first_not_of(" \t");
    return b == std::string::npos ? std::string() : v.substr(b);
}

// 和 pjournal 共用同一个键:两台程序在服务器眼里就是同一台设备,激活一次两边都能用。
std::string client_id() {
    std::string id = g_settings.get("xiaozhi_client_id");
    if(!id.empty()) return id;
    unsigned char u[16];
    if(RAND_bytes(u, sizeof(u)) != 1) return std::string();
    u[6] = (unsigned char)((u[6] & 0x0F) | 0x40);
    u[8] = (unsigned char)((u[8] & 0x3F) | 0x80);
    char buf[40];
    snprintf(buf, sizeof(buf), "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13],
             u[14], u[15]);
    id = buf;
    g_settings.set("xiaozhi_client_id", id);
    return id;
}

std::string ota_url() {
    return g_settings.get("xiaozhi_ota_url", "https://api.tenclass.net/xiaozhi/ota/");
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

// ── OTA ─────────────────────────────────────────────────────────────────────

XzOta xz_ota_check() {
    XzOta o;
    const std::string mac = mac_address();
    const std::string cid = client_id();
    if(mac.empty() || cid.empty()) {
        o.error = mac.empty() ? "读不到网卡 MAC" : "生成不了 Client-Id";
        return o;
    }
    const std::string body = "{\"version\":2,\"language\":\"zh-CN\",\"mac_address\":\"" + mac +
                             "\",\"chip_model_name\":\"esp32s3\","
                             "\"application\":{\"name\":\"aichat\",\"version\":\"0.1.0\"}}";
    std::vector<std::string> headers = {
        "Activation-Version:1",
        "Device-Id:" + mac,
        "Client-Id:" + cid,
        "User-Agent:aichat-typix/0.1",
    };
    HttpResult r = http_request("POST", ota_url(), headers, body);
    if(!r.ok) {
        o.error = r.error;
        return o;
    }
    if(r.status != 200) {
        o.error = "服务器返回 " + std::to_string(r.status);
        return o;
    }
    o.ok = true;
    JsonValue root = JsonValue::parse(r.body);
    if(root.isObject()) {
        if(root.has("activation")) {
            const JsonValue &a = root["activation"];
            o.code = a["code"].asString();
            o.message = a["message"].asString();
        }
        if(root.has("websocket")) {
            const JsonValue &w = root["websocket"];
            o.ws_url = w["url"].asString();
            o.token = w["token"].asString();
            o.ws_version = w["version"].asInt(3);
            if(!o.ws_url.empty()) o.bound = true;
        }
    }
    if(!o.bound && o.code.empty() && o.message.empty()) o.message = "服务器没有返回激活信息";
    return o;
}

// ── WebSocket 客户端 ────────────────────────────────────────────────────────

namespace {

struct WsClient {
    int fd = -1;
    SSL_CTX *ctx = nullptr;
    SSL *ssl = nullptr;
    std::string rx;
    std::string err;
    bool open = false;
    // 分片消息的拼装状态(websocket 允许一条消息拆成多帧)
    std::string frag;
    unsigned char frag_op = 0;
    bool in_frag = false;

    ~WsClient() { close(); }

    void close() {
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

    int raw_read(char *buf, size_t n) {
        if(ssl) return SSL_read(ssl, buf, (int)n);
        return (int)::read(fd, buf, n);
    }

    void raw_write(const char *buf, size_t n) {
        size_t sent = 0;
        while(sent < n) {
            if(ssl) {
                int w = SSL_write(ssl, buf + sent, (int)(n - sent));
                if(w > 0) {
                    sent += (size_t)w;
                    continue;
                }
                int e = SSL_get_error(ssl, w);
                if(e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) continue;
                return;
            }
            ssize_t w = ::write(fd, buf + sent, n - sent);
            if(w > 0) {
                sent += (size_t)w;
                continue;
            }
            if(w < 0 && (errno == EAGAIN || errno == EINTR)) continue;
            return;
        }
    }

    // 把内核/SSL 里已到的字节搬进 rx。超时不算错(返回 true)。
    bool flush(int timeout_ms) {
        int64_t deadline = now_ms() + timeout_ms;
        for(;;) {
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

    bool send_frame(unsigned char opcode, const std::string &payload) {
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
        raw_write(f.data(), f.size());
        return true;
    }

    bool send_text(const std::string &s) { return send_frame(0x1, s); }
    bool send_ping() { return send_frame(0x9, std::string()); }
    bool send_pong(const std::string &p) { return send_frame(0xA, p); }

    // 从 rx 里取一帧。1=取到,0=还不够,-1=协议错。
    int take_frame(unsigned char &opcode, bool &fin, std::string &payload) {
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

    // 收一条完整消息。1=有消息,0=没有,-1=连接断了。
    int poll_msg(std::string &msg, unsigned char &opcode, int timeout_ms) {
        if(!open) return -1;
        msg.clear();

        if(!flush(timeout_ms)) {
            err = "连接被关闭";
            close();
            return -1;
        }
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
            if(op == 0x8) {   // close
                err = "对端关闭";
                close();
                return -1;
            }
            if(op == 0x9) {   // ping
                send_pong(payload);
                continue;
            }
            if(op == 0xA) continue;   // pong

            if(op == 0x0) {   // continuation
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

    bool connect_to(const std::string &url, const std::vector<std::string> &extra) {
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
        raw_write(req.data(), req.size());

        // 读响应头
        int64_t deadline = now_ms() + 15000;
        size_t hdr_end = std::string::npos;
        while(now_ms() < deadline) {
            hdr_end = rx.find("\r\n\r\n");
            if(hdr_end != std::string::npos) break;
            if(!flush((int)(deadline - now_ms()))) {
                err = "握手时连接断开";
                close();
                return false;
            }
        }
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
};

// ── 后台线程 ────────────────────────────────────────────────────────────────

std::mutex g_mu;
std::queue<std::string> g_outbox;
std::queue<XzEvent> g_events;
std::string g_status = "小智:未连接";
std::atomic<bool> g_ready_flag{false};
std::atomic<bool> g_stop_req{false};
std::atomic<bool> g_reconnect_req{false};
std::atomic<bool> g_abort_req{false};
std::thread g_thread;
std::atomic<bool> g_started{false};

void set_status(const std::string &s) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_status = s;
}

void emit(XzEventKind k, const std::string &t) {
    std::lock_guard<std::mutex> lk(g_mu);
    while(g_events.size() > 256) g_events.pop();
    XzEvent e;
    e.kind = k;
    e.text = t;
    g_events.push(std::move(e));
}

void handle_server_message(const std::string &msg, std::string &session_id, bool &hello_done) {
    JsonValue root = JsonValue::parse(msg);
    if(!root.isObject()) return;
    const std::string type = root["type"].asString();
    if(type == "hello") {
        if(root.has("session_id")) session_id = root["session_id"].asString();
        hello_done = true;
        g_ready_flag = true;
        set_status("小智:已连接");
    } else if(type == "tts") {
        const std::string state = root["state"].asString();
        if(state == "sentence_start") {
            if(root.has("text")) emit(XzEventKind::Delta, root["text"].asString());
        } else if(state == "stop") {
            emit(XzEventKind::Done, "");
        }
    } else if(type == "stt") {
        // 文字输入时服务器会把我们发的那句回显回来,界面上已经有了,不用它
    } else if(type == "alert") {
        emit(XzEventKind::Error, root["message"].asString("小智返回告警"));
    } else if(type == "system") {
        // 服务器让重启之类,这里只提示
        emit(XzEventKind::Status, "小智:" + root["command"].asString());
    }
    // mcp / llm 之类的忽略
}

void worker() {
    WsClient ws;
    std::string session_id;
    bool hello_done = false;
    int64_t last_ping = 0;
    int backoff_ms = 1000;

    while(!g_stop_req.load()) {
        if(g_reconnect_req.exchange(false)) {
            ws.close();
            session_id.clear();
            hello_done = false;
            g_ready_flag = false;
        }

        if(!ws.open) {
            set_status("小智:正在获取配置…");
            XzOta ota = xz_ota_check();
            if(!ota.ok) {
                set_status("小智:" + (ota.error.empty() ? "OTA 请求失败" : ota.error));
            } else if(!ota.bound) {
                set_status(ota.code.empty() ? "小智:未激活"
                                            : ("小智未激活:去 xiaozhi.me 输 " + ota.code));
            } else {
                std::vector<std::string> hdrs = {
                    "Authorization: Bearer " + ota.token,
                    "Protocol-Version: 3",
                    "Device-Id: " + mac_address(),
                    "Client-Id: " + client_id(),
                };
                if(ws.connect_to(ota.ws_url, hdrs)) {
                    std::string hello = "{\"type\":\"hello\",\"version\":3,\"features\":{},"
                                        "\"transport\":\"websocket\",\"audio_params\":{\"format\":"
                                        "\"opus\",\"sample_rate\":16000,\"channels\":1,"
                                        "\"frame_duration\":60}}";
                    ws.send_text(hello);
                    set_status("小智:正在握手");
                    backoff_ms = 1000;
                } else {
                    set_status("小智连接失败:" + ws.err);
                }
            }
            if(!ws.open) {
                // 退避等待,期间还要能被 stop / reconnect 打断
                for(int i = 0; i < backoff_ms / 100 && !g_stop_req.load(); ++i) {
                    if(g_reconnect_req.load()) break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
                if(backoff_ms < 30000) backoff_ms *= 2;
                continue;
            }
        }

        std::string msg;
        unsigned char opcode = 0;
        int r = ws.poll_msg(msg, opcode, 150);
        if(r < 0) {
            session_id.clear();
            hello_done = false;
            g_ready_flag = false;
            set_status("小智:" + (ws.err.empty() ? std::string("连接断开") : ws.err));
            continue;
        }
        if(r > 0 && opcode == 0x1) handle_server_message(msg, session_id, hello_done);
        // 二进制帧是 TTS 的 opus 音频,这台设备不播,直接丢

        std::string out;
        bool have = false;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            if(!g_outbox.empty()) {
                out = g_outbox.front();
                g_outbox.pop();
                have = true;
            }
        }
        if(have && hello_done) {
            std::string payload = "{";
            if(!session_id.empty())
                payload += "\"session_id\":\"" + json_escape(session_id) + "\",";
            payload += "\"type\":\"listen\",\"state\":\"detect\",\"text\":\"" + json_escape(out) +
                       "\"}";
            ws.send_text(payload);
        } else if(have) {
            // 还没握手完,塞回去等下一轮(不丢用户的话)
            std::lock_guard<std::mutex> lk(g_mu);
            g_outbox.push(out);
        }

        if(g_abort_req.exchange(false) && hello_done) {
            std::string payload = "{";
            if(!session_id.empty())
                payload += "\"session_id\":\"" + json_escape(session_id) + "\",";
            payload += "\"type\":\"abort\",\"reason\":\"user\"}";
            ws.send_text(payload);
            emit(XzEventKind::Done, "");
        }

        int64_t now = now_ms();
        if(now - last_ping > 25000) {
            ws.send_ping();
            last_ping = now;
        }
    }
    ws.close();
    g_ready_flag = false;
}

}  // namespace

// ── 对外接口 ────────────────────────────────────────────────────────────────

void xz_start() {
    if(g_started.exchange(true)) return;
    g_stop_req = false;
    g_thread = std::thread(worker);
}

void xz_stop() {
    if(!g_started.exchange(false)) return;
    g_stop_req = true;
    if(g_thread.joinable()) g_thread.join();
}

bool xz_running() { return g_started.load(); }

std::string xz_status() {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_status;
}

bool xz_ready() { return g_ready_flag.load(); }

void xz_reconnect() { g_reconnect_req = true; }

void xz_send_text(const std::string &text) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_outbox.push(text);
}

void xz_abort() {
    // 清掉还没发出去的输入,并让 worker 给服务器发一条 abort 让它停止生成
    {
        std::lock_guard<std::mutex> lk(g_mu);
        while(!g_outbox.empty()) g_outbox.pop();
    }
    g_abort_req = true;
}

bool xz_poll(XzEvent &out) {
    std::lock_guard<std::mutex> lk(g_mu);
    if(g_events.empty()) return false;
    out = g_events.front();
    g_events.pop();
    return true;
}
