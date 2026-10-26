#include "xiaozhi.h"

#include "audio_pipe.h"  // kVoiceRate
#include "json_parser.h"
#include "json_utils.h"
#include "log.h"
#include "opus_abi.h"
#include "store.h"
#include "ws.h"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <openssl/rand.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

using va::WsClient;  // WsClient 在 va 里,而这个匿名 namespace 在全局

int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

// ── HTTP:起 curl 子进程 ─────────────────────────────────────────────────────
//
// 用现成的 curl 而不是静态链一份 HTTP 客户端。aichat 和 flomo 都是这个路子,区别是
// 它们要 SSE 流式读,daemon 只要一次性的 POST —— 所以这里不复用 chat_http.cpp 那
// 13000 字节,写个四十行的就够。
//
// 请求体走临时文件而不是 stdin 管道:少一条双向管道要照看。**不能用 popen** —— URL 和
// token 是服务器给的,过一遍 shell 就是一个注入口子,必须 fork/execvp 传 argv。

struct HttpResult {
    bool ok = false;
    int status = 0;
    std::string body;
    std::string error;
};

HttpResult http_post_json(const std::string &url, const std::vector<std::string> &headers,
                          const std::string &body) {
    HttpResult r;

    char tmpl[] = "/tmp/va-ota-XXXXXX";
    const int tfd = mkstemp(tmpl);
    if(tfd < 0) {
        r.error = std::string("建不了临时文件: ") + strerror(errno);
        return r;
    }
    size_t wrote = 0;
    while(wrote < body.size()) {
        ssize_t n = write(tfd, body.data() + wrote, body.size() - wrote);
        if(n <= 0) {
            if(n < 0 && errno == EINTR) continue;
            close(tfd);
            remove(tmpl);
            r.error = "写临时文件失败";
            return r;
        }
        wrote += (size_t)n;
    }
    close(tfd);

    std::vector<std::string> args = {"curl", "-sS", "--max-time", "20", "-X", "POST", "-w",
                                     "\n%{http_code}", "--data-binary",
                                     std::string("@") + tmpl};
    for(const std::string &h : headers) {
        args.push_back("-H");
        args.push_back(h);
    }
    args.push_back(url);

    int pipefd[2];
    if(pipe(pipefd) != 0) {
        remove(tmpl);
        r.error = "pipe 失败";
        return r;
    }

    const pid_t pid = fork();
    if(pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        remove(tmpl);
        r.error = "fork 失败";
        return r;
    }
    if(pid == 0) {
        // 子进程:stdin 给 /dev/null,stderr 并到 stdout(-sS 的错误信息就跟着正文回来,
        // 拿不到状态码时直接当错误报给用户)。O_CLOEXEC 的那些 fd 不能让 curl 继承。
        close(pipefd[0]);
        int devnull = open("/dev/null", O_RDWR);
        if(devnull >= 0) {
            dup2(devnull, 0);
            if(devnull > 2) close(devnull);
        }
        dup2(pipefd[1], 1);
        dup2(pipefd[1], 2);
        if(pipefd[1] > 2) close(pipefd[1]);
        std::vector<char *> argv;
        argv.reserve(args.size() + 1);
        for(std::string &a : args) argv.push_back(const_cast<char *>(a.c_str()));
        argv.push_back(nullptr);
        execvp("curl", argv.data());
        _exit(127);
    }

    close(pipefd[1]);
    std::string out;
    char buf[4096];
    for(;;) {
        ssize_t n = read(pipefd[0], buf, sizeof(buf));
        if(n > 0) {
            out.append(buf, (size_t)n);
            if(out.size() > 1u << 20) break;  // OTA 响应很小,这么大了说明不对劲
            continue;
        }
        if(n < 0 && errno == EINTR) continue;
        break;
    }
    close(pipefd[0]);
    remove(tmpl);

    int status = 0;
    if(waitpid(pid, &status, 0) < 0) {
        r.error = "等 curl 失败";
        return r;
    }
    if(!WIFEXITED(status)) {
        r.error = "curl 异常结束";
        return r;
    }
    if(WEXITSTATUS(status) == 127) {
        r.error = "找不到 curl";
        return r;
    }

    // curl 把状态码顶在最后一行
    const size_t nl = out.rfind('\n');
    if(nl == std::string::npos) {
        r.error = out.empty() ? "curl 没有输出" : out;
        return r;
    }
    r.status = atoi(out.c_str() + nl + 1);
    r.body = out.substr(0, nl);
    if(r.status == 0) {
        r.error = r.body.empty() ? "curl 失败" : r.body;
        return r;
    }
    r.ok = true;
    return r;
}

// ── 设备身份 ────────────────────────────────────────────────────────────────

std::string primary_mac() {
    // 取第一块不是 lo、地址不是全零的网卡。OTA 认 Device-Id 这个头,内容随便填一个
    // 稳定值就行,不非得真是 MAC(小智的 esp32 固件填的也是 MAC)。
    for(const char *dir : {"/sys/class/net/wlan0/address", "/sys/class/net/eth0/address"}) {
        FILE *f = fopen(dir, "r");
        if(!f) continue;
        char line[64] = {0};
        const bool got = fgets(line, sizeof(line), f) != nullptr;
        fclose(f);
        if(!got) continue;
        std::string v(line);
        while(!v.empty() && (v.back() == '\n' || v.back() == '\r' || v.back() == ' ')) v.pop_back();
        if(!v.empty() && v != "00:00:00:00:00:00") return v;
    }
    return std::string();
}

std::string client_id() {
    const std::string cached = va::config_get("client_id");
    if(!cached.empty()) return cached;

    unsigned char u[16];
    if(RAND_bytes(u, sizeof(u)) != 1) return std::string();
    u[6] = (unsigned char)((u[6] & 0x0F) | 0x40);
    u[8] = (unsigned char)((u[8] & 0x3F) | 0x80);
    char buf[40];
    snprintf(buf, sizeof(buf), "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13],
             u[14], u[15]);
    va::config_set("client_id", buf);
    return buf;
}

// ── OTA ─────────────────────────────────────────────────────────────────────

struct Ota {
    bool bound = false;      // 有 ws_url/token,可以直接连
    std::string ws_url;
    std::string token;
    std::string code;        // 没绑定时服务器给的 6 位激活码
    std::string message;
};

// force=false 时优先吃 state/ 里的缓存 —— 每次长按都打一次 HTTPS 太浪费。
// 返回 false 时 err 里有原因。
//
// 加锁是因为启动时的 probe() 和长按时的 begin() 会从两条线程进来,而两边都在
// 读改同一份缓存文件。锁包住整个函数(含那次 POST)是有意的:两个 OTA 本来也不该
// 同时在飞。
bool ota_get(Ota &o, bool force, std::string &err) {
    static std::mutex mu;
    std::lock_guard<std::mutex> lk(mu);

    if(!force) {
        const std::string url = va::state_get("xz_ws_url");
        const std::string tok = va::state_get("xz_token");
        if(!url.empty() && !tok.empty()) {
            o.bound = true;
            o.ws_url = url;
            o.token = tok;
            return true;
        }
    }

    const std::string mac = primary_mac();
    const std::string cid = client_id();
    if(mac.empty() || cid.empty()) {
        err = mac.empty() ? "读不到网卡 MAC" : "生成不了 Client-Id";
        return false;
    }

    const std::string body =
        "{\"version\":2,\"language\":\"zh-CN\",\"mac_address\":\"" + json_escape(mac) +
        "\",\"chip_model_name\":\"esp32s3\",\"application\":{\"name\":\"typix-voice-agent\","
        "\"version\":\"0.1.0\"}}";
    const std::vector<std::string> headers = {
        "Activation-Version:1",
        "Device-Id:" + mac,
        "Client-Id:" + cid,
        "User-Agent:typix-voice-agent/0.1",
    };
    const std::string url = va::config_get("ota_url", "https://api.tenclass.net/xiaozhi/ota/");

    const HttpResult r = http_post_json(url, headers, body);
    if(!r.ok) {
        err = r.error.empty() ? "OTA 请求失败" : r.error;
        return false;
    }
    if(r.status != 200) {
        err = "OTA 服务器返回 " + std::to_string(r.status);
        return false;
    }

    const JsonValue root = JsonValue::parse(r.body);
    if(!root.isObject()) {
        err = "OTA 响应不是 JSON 对象";
        return false;
    }
    if(root.has("activation")) {
        const JsonValue &a = root["activation"];
        o.code = a["code"].asString();
        o.message = a["message"].asString();
    }
    if(root.has("websocket")) {
        const JsonValue &w = root["websocket"];
        o.ws_url = w["url"].asString();
        o.token = w["token"].asString();
    }
    // 判定「能不能直接连」只看有没有激活码,**不能**只看 url/token 非空:没激活时
    // 服务器照样把 websocket 段填满,只是 token 是个占位的 "test-token",拿去连必然
    // 被拒。有 activation.code 就是还没绑设备。
    if(o.code.empty() && !o.ws_url.empty() && !o.token.empty()) o.bound = true;

    if(o.bound) {
        va::state_set("xz_ws_url", o.ws_url);
        va::state_set("xz_token", o.token);
        va::state_clear("activation_code");
        va::state_set("status", "就绪");
    } else {
        // 没绑定:把激活码露出来让 launcher 显示。缓存要清掉,不然下次 begin() 会拿
        // 那份占位 token 去连,报一个看不懂的握手失败。
        va::state_clear("xz_ws_url");
        va::state_clear("xz_token");
        va::state_set("activation_code", o.code);
        va::state_set("status", o.code.empty() ? "未激活" : ("未激活:去 xiaozhi.me 输 " + o.code));
        va::log_msg("小智未激活,激活码 %s(去 xiaozhi.me 输进去)",
                    o.code.empty() ? "(服务器没给)" : o.code.c_str());
    }
    return true;
}

// ── opus ────────────────────────────────────────────────────────────────────

OpusEncoder *enc_create() {
    int e = 0;
    OpusEncoder *enc = opus_encoder_create(va::kVoiceRate, 1, OPUS_APPLICATION_VOIP, &e);
    if(!enc) return nullptr;
    // 这就是块 1GHz 的 A53,而且还要同时管着录音和界面回放,复杂度别拉满。
    opus_encoder_ctl(enc, OPUS_SET_BITRATE_REQUEST, 24000);
    opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY_REQUEST, 5);
    opus_encoder_ctl(enc, OPUS_SET_SIGNAL_REQUEST, OPUS_SIGNAL_VOICE);
    opus_encoder_ctl(enc, OPUS_SET_INBAND_FEC_REQUEST, 1);
    opus_encoder_ctl(enc, OPUS_SET_PACKET_LOSS_PERC_REQUEST, 10);
    return enc;
}

OpusDecoder *dec_create(int rate) {
    int e = 0;
    return opus_decoder_create(rate, 1, &e);
}

// ── 会话状态 ────────────────────────────────────────────────────────────────

// 说完之后连接留多久。留着的这段时间没有服务器流量,radio 不会被叫醒(我们不主动
// ping),所以纯赚 —— 用户连着说两句时省掉一次 TLS。
constexpr int64_t kIdleKeepMs = 120000;
constexpr int kHelloWaitMs = 6000;
constexpr int kReplyWaitMs = 30000;
// 一条消息都还没来时等这么久(ASR + LLM 的思考时间都算在里面)。
constexpr int kReplyFirstMs = 12000;
// 已经开口之后,这么久没有新的消息就当它说完了。**不能只等 tts stop**:这台服务器发
// stop 的时机不稳 —— 2026-09-26 12:53/12:54 两轮是真发了,而且就落在整段音频放完的
// 那一刻;更早那批日志里却一条都没有(那会儿二进制帧的协议头还没修,服务器收完上行几秒
// 就把连接掐了,reply 根本走不完,所以「它不发 stop」这个结论是拿一批到不了那一步的
// 日志得出来的,不作数)。只等它,它不发的那几轮就要白等满 kReplyWaitMs。
// 3 秒是留给「句子和句子之间」的合成空档的余量。
constexpr int kReplyQuietMs = 3000;

// 协议版本 3 的音频帧不是裸 opus,而是要套一层 4 字节头:
//     type(1) + reserved(1) + payload_size(2, 网络序)
// 我们在握手头里声明的是 Protocol-Version: 3,却按裸 opus 发 —— 服务器就把 opus 的头
// 4 个字节当成这个头去解,回一句 "Error occurred while processing message" 然后掐连接。
// 2026-09-26 用 python 探针逐项对照确认:同样 2 秒音频,裸发必挂、套头发就正常。
constexpr unsigned char kBinTypeAudio = 0;

void send_audio(WsClient &ws, const unsigned char *pkt, size_t n) {
    std::string f;
    f.reserve(n + 4);
    f.push_back((char)kBinTypeAudio);
    f.push_back('\0');
    f.push_back((char)((n >> 8) & 0xFF));
    f.push_back((char)(n & 0xFF));
    f.append((const char *)pkt, n);
    ws.send_binary(f);
}

// 下行音频是同一套头。只认「头里声明的长度正好等于剩余字节数」的那种,对不上就原样
// 返回 —— 万一服务器某个方向发的是裸 opus,也不至于把 4 字节垃圾喂给解码器。
std::string unwrap_audio(const std::string &pkt) {
    if(pkt.size() > 4) {
        const size_t n = ((size_t)(unsigned char)pkt[2] << 8) | (size_t)(unsigned char)pkt[3];
        if(n + 4 == pkt.size()) return pkt.substr(4);
    }
    return pkt;
}

struct Session {
    WsClient ws;
    std::string session_id;
    bool hello_done = false;
    int64_t last_use = 0;

    bool active = false;
    OpusEncoder *enc = nullptr;

    // 上行攒帧
    std::vector<int16_t> tx;
    size_t tx_head = 0;

    // 下行。语音不攒,解码一帧就立刻送声卡 —— 攒齐整段再放的话第一声要等到松手后
    // 十几秒,人早就以为没反应了。
    OpusDecoder *dec = nullptr;
    int dec_rate = va::kVoiceRate;
    va::Speaker spk;
    std::vector<std::string> sentences;
    std::string heard;
    bool got_tts = false;
    bool spoke = false;  // 已经进过 reply 阶段(浮层照它切词)
    std::string err;
};

Session &S() {
    static Session s;
    return s;
}

void send_listen(Session &s, const char *state, const char *mode) {
    std::string p = "{";
    if(!s.session_id.empty()) p += "\"session_id\":\"" + json_escape(s.session_id) + "\",";
    p += "\"type\":\"listen\",\"state\":\"";
    p += state;
    p += "\"";
    if(mode) {
        p += ",\"mode\":\"";
        p += mode;
        p += "\"";
    }
    p += "}";
    s.ws.send_text(p);
}

void flush_tx(Session &s, bool pad) {
    while(s.tx.size() - s.tx_head >= (size_t)kOpusFrameSamples) {
        unsigned char out[1024];
        const int len = opus_encode(s.enc, s.tx.data() + s.tx_head, kOpusFrameSamples, out,
                                    (opus_int32)sizeof(out));
        if(len > 0) send_audio(s.ws, out, (size_t)len);
        else if(len < 0) va::log_msg("opus 编码失败:%s", opus_strerror(len));
        s.tx_head += kOpusFrameSamples;
    }
    if(pad) {
        // 松手时最后那截往往不满一帧。补零凑满发出去,不然句尾会被切掉。
        const size_t rest = s.tx.size() - s.tx_head;
        if(rest > 0) {
            int16_t frame[kOpusFrameSamples] = {0};
            memcpy(frame, s.tx.data() + s.tx_head, rest * sizeof(int16_t));
            unsigned char out[1024];
            const int len = opus_encode(s.enc, frame, kOpusFrameSamples, out, (opus_int32)sizeof(out));
            if(len > 0) send_audio(s.ws, out, (size_t)len);
            s.tx_head = s.tx.size();
        }
    }
    if(s.tx_head > 65536) {
        s.tx.erase(s.tx.begin(), s.tx.begin() + (long)s.tx_head);
        s.tx_head = 0;
    }
}

// 一旦要开口了(有语音在放,或者服务器把第一句文字送来了),浮层就该从「在想」翻成
// 「回话」——不能等整段放完,那时候说都说完一遍了。
void mark_speaking(Session &s) {
    if(s.spoke) return;
    s.spoke = true;
    va::state_set("phase", "reply");
}

void decode_bin(Session &s, const std::string &pkt_raw) {
    const std::string pkt = unwrap_audio(pkt_raw);
    if(!s.dec) s.dec = dec_create(s.dec_rate);
    if(!s.dec) return;
    int16_t buf[8192];
    const int n = opus_decode(s.dec, (const unsigned char *)pkt.data(), (opus_int32)pkt.size(), buf,
                              (int)(sizeof(buf) / sizeof(buf[0])), 0);
    if(n <= 0) {
        va::log_msg("opus 解码失败:%s", opus_strerror(n));
        return;
    }
    mark_speaking(s);
    if(!s.spk.write(buf, (size_t)n, s.dec_rate) && !s.spk.is_open())
        va::log_msg("放不出来(声卡被占着?)");
}

// 处理一条服务端文本消息。返回 true 表示这条就是 tts stop(回复结束)。
// 已经攒下来的回复拼成一块,给 launcher 的浮层显示。不用等 tts stop —— 话说到一半
// 浮层上就有字了,和喇叭里听到的同步。
std::string joined_reply(const std::vector<std::string> &sentences) {
    std::string out;
    for(const std::string &t : sentences) {
        if(!out.empty()) out += "\n";
        out += t;
    }
    return out;
}

bool handle_text(Session &s, const std::string &msg) {
    const JsonValue root = JsonValue::parse(msg);
    if(!root.isObject()) return false;
    const std::string type = root["type"].asString();

    if(type == "hello") {
        if(root.has("session_id")) s.session_id = root["session_id"].asString();
        // 服务器 hello 里的 audio_params 是**它下行 TTS** 用的格式(实测报 24000)。
        // 在这儿就改掉解码器采样率,别等 tts start —— 那之前的音频会按 16k 硬解成走调的。
        if(root.has("audio_params")) {
            const int rate = root["audio_params"]["sample_rate"].asInt(0);
            if(rate > 0 && rate != s.dec_rate) {
                va::log_msg("服务器下行 %d Hz,解码器按这个建", rate);
                s.dec_rate = rate;
            }
        }
        s.hello_done = true;
        return false;
    }
    if(type == "stt") {
        s.heard = root["text"].asString();
        if(!s.heard.empty()) {
            va::log_msg("小智听到:%s", s.heard.c_str());
            // 识别结果比回复早到。先落盘,浮层上就能立刻把「听到了什么」摆出来 ——
            // 认错字的时候人能一眼看出来,不用等那句回复。
            va::state_set("heard", s.heard);
        }
        return false;
    }
    if(type == "tts") {
        const std::string state = root["state"].asString();
        if(state == "start") {
            // 服务器开口了,这一轮从现在起算「在回话」——浮层跟着翻,同时它还是
            // finish() 判断「这条 stop 是不是这一轮的」的依据。
            mark_speaking(s);
            // 有的服务器在这里报采样率。报了就照它建解码器 —— 按 16k 硬解一个 24k
            // 的流,出来是走调的。
            const int rate = root["sample_rate"].asInt(0);
            if(rate > 0 && rate != s.dec_rate) {
                va::log_msg("TTS 采样率是 %d,重建解码器", rate);
                if(s.dec) opus_decoder_destroy(s.dec);
                s.dec = nullptr;
                s.dec_rate = rate;
            }
        } else if(state == "sentence_start") {
            const std::string t = root["text"].asString();
            if(!t.empty()) {
                va::log_msg("小智说:%s", t.c_str());
                s.sentences.push_back(t);
                mark_speaking(s);
                va::state_set("reply", joined_reply(s.sentences));
            }
        } else if(state == "stop") {
            va::log_msg("收到 tts stop");
            return true;
        }
        return false;
    }
    if(type == "alert") {
        s.err = root["message"].asString("小智返回告警");
        return true;
    }
    // 没认出来的下行。留着这行是因为「回复为什么收不了尾」这类问题全看服务器到底发了
    // 什么 —— 少一条消息就是一个查不出原因的 12 秒卡顿。
    if(!type.empty()) va::log_msg("下行未处理(%s):%.200s", type.c_str(), msg.c_str());
    return false;
}

// 把 socket 里已经躺着的消息全扔掉,顺便确认这条连接还活着(服务器可能趁我们闲着的
// 时候把它收了)。只在开新一轮之前用:上一轮我们不等服务器的 tts stop 就收摊了(见
// kReplyQuietMs),那条 stop 会在闲着的这段时间飘进来;不扔掉的话它会被下一轮的
// finish() 当成「回复结束」,下一按就立刻返回一个空回复。
void drain_stale(Session &s) {
    if(!s.ws.open) return;
    std::string msg;
    unsigned char op = 0;
    for(int i = 0; i < 500; i++) {
        const int n = s.ws.poll_msg(msg, op, 1);
        if(n <= 0) return;
    }
}

// 连上 + hello。ws 已经 open 就直接复用。
bool ensure_ws(Session &s, std::string &err) {
    const int64_t now = now_ms();
    if(s.ws.open && now - s.last_use > kIdleKeepMs) {
        // 热着的时间太久了。服务器那边多半已经把这个 session 收了,不如干净地重来。
        va::log_msg("小智连接闲了太久,重连");
        s.ws.close();
    }
    if(s.ws.open) {
        drain_stale(s);
        if(s.ws.open) return true;
        va::log_msg("热连接已经断了,重连");
    }

    for(int attempt = 0; attempt < 2; ++attempt) {
        Ota ota;
        if(!ota_get(ota, attempt > 0, err)) return false;
        if(!ota.bound) {
            err = ota.code.empty() ? "小智未激活" : ("小智未激活,去 xiaozhi.me 输 " + ota.code);
            return false;
        }

        const std::vector<std::string> hdrs = {
            "Authorization: Bearer " + ota.token,
            "Protocol-Version: 3",
            "Device-Id: " + primary_mac(),
            "Client-Id: " + client_id(),
        };
        if(!s.ws.connect_to(ota.ws_url, hdrs)) {
            err = s.ws.err;
            // 缓存里的 token 可能已经被服务器换了。第二圈强制重拉一次 OTA 再试。
            if(attempt == 0) {
                va::log_msg("小智直接连失败(%s),重拉 OTA 再试一次", err.c_str());
                continue;
            }
            return false;
        }

        s.session_id.clear();
        s.hello_done = false;
        const std::string hello =
            "{\"type\":\"hello\",\"version\":3,\"features\":{},\"transport\":\"websocket\","
            "\"audio_params\":{\"format\":\"opus\",\"sample_rate\":16000,\"channels\":1,"
            "\"frame_duration\":60}}";
        s.ws.send_text(hello);

        const int64_t deadline = now_ms() + kHelloWaitMs;
        while(now_ms() < deadline) {
            std::string msg;
            unsigned char op = 0;
            const int n = s.ws.poll_msg(msg, op, 200);
            if(n < 0) {
                err = s.ws.err;
                break;
            }
            if(n > 0 && op == 0x1) {
                if(handle_text(s, msg)) break;  // alert / 提前来的 tts stop
                if(s.hello_done) return true;
            }
        }
        if(s.hello_done) return true;
        if(err.empty()) err = "小智握手超时";
        s.ws.close();
        if(attempt == 0) continue;
        return false;
    }
    return false;
}

}  // namespace

namespace va {
namespace xz {

bool probe(std::string &err) {
    Ota ota;
    if(!ota_get(ota, true, err)) {
        state_set("status", "连接失败:" + err);
        return false;
    }
    err.clear();
    return true;
}

bool begin(std::string &err) {
    Session &s = S();
    s.active = false;
    if(s.enc) {
        opus_encoder_destroy(s.enc);
        s.enc = nullptr;
    }
    if(s.dec) {
        opus_decoder_destroy(s.dec);
        s.dec = nullptr;
    }

    if(!ensure_ws(s, err)) {
        state_set("status", "连接失败:" + err);
        return false;
    }

    s.enc = enc_create();
    if(!s.enc) {
        err = "opus 编码器建不起来";
        return false;
    }

    s.tx.clear();
    s.tx_head = 0;
    s.spk.finish();  // 上一轮要是没走完,声卡得先还回去
    s.sentences.clear();
    s.heard.clear();
    s.err.clear();
    s.got_tts = false;
    s.spoke = false;
    s.dec_rate = kVoiceRate;

    send_listen(s, "start", "manual");
    s.active = true;
    s.last_use = now_ms();
    state_set("status", "听你说…");
    return true;
}

bool feed(const int16_t *mono16k, size_t n) {
    Session &s = S();
    if(!s.active || !s.enc) return false;
    s.tx.insert(s.tx.end(), mono16k, mono16k + n);
    flush_tx(s, false);  // 攒够 60ms 就发一帧,不满的留到下一块
    return true;
}

Reply finish() {
    Session &s = S();
    Reply r;
    if(!s.active || !s.enc) {
        r.error = "没有进行中的会话";
        return r;
    }
    state_set("status", "等小智回话…");

    const int64_t t_reply = now_ms();
    flush_tx(s, true);
    send_listen(s, "stop", nullptr);

    const int64_t deadline = now_ms() + kReplyWaitMs;
    int64_t last_recv = now_ms();
    bool done = false;
    while(now_ms() < deadline && !done) {
        std::string msg;
        unsigned char op = 0;
        const int n = s.ws.poll_msg(msg, op, 200);
        if(n < 0) {
            r.error = s.ws.err.empty() ? std::string("连接断了") : s.ws.err;
            break;
        }
        if(n > 0) {
            last_recv = now_ms();
            if(op == 0x2) {
                s.got_tts = true;
                decode_bin(s, msg);
            } else if(op == 0x1) {
                if(handle_text(s, msg)) {
                    // error 一律当场收场;tts stop 只认这一轮开口之后的 —— 上一轮收摊
                    // 早(见 kReplyQuietMs),服务器迟到的那条 stop 会在这轮刚开头飘
                    // 进来,认了它这轮就立刻以空回复收场。
                    if(!s.err.empty() || s.spoke) done = true;
                }
            }
        } else {
            // 还没开口时给足思考时间,开口之后就只等一句的合成空档 —— 服务器没发
            // tts stop(或者发晚了)的时候,这里就是唯一的收尾判据。
            const int quiet = s.spoke ? kReplyQuietMs : kReplyFirstMs;
            if(now_ms() - last_recv > quiet) {
                if(s.spoke) va::log_msg("静了 %dms 没新消息,当它说完了", quiet);
                else r.error = "小智半天没回话";
                break;
            }
        }
    }

    if(s.enc) {
        opus_encoder_destroy(s.enc);
        s.enc = nullptr;
    }
    s.active = false;
    s.last_use = now_ms();

    if(r.error.empty() && !s.err.empty()) r.error = s.err;
    r.heard = s.heard;
    r.text = joined_reply(s.sentences);
    // 关声卡(尾巴补静音)。是不是真出过声、共放了多久,看它返回的和 frames_played()。
    r.played = s.spk.finish();
    // 播了多少秒 vs 这段回复总共花了多少墙钟。两个数一除就是「放得比说得快还是慢」——
    // 小于 1 就是声卡一直在饿(听起来断断续续),差值就是饿掉的时间。8.3 秒/29.6 秒
    // 那次断断续续就是这么看出来的(2026-09-26),别删。
    if(r.played)
        va::log_msg("回复语音 %.1f 秒 / 墙钟 %.1f 秒", (double)s.spk.frames_played() / (double)va::kUacRate,
                    (double)(now_ms() - t_reply) / 1000.0);
    r.ok = r.error.empty() && (r.played || !r.text.empty());

    if(r.ok) state_set("status", "就绪");
    else if(!r.error.empty()) state_set("status", "回复失败:" + r.error);
    return r;
}

void abort() {
    Session &s = S();
    if(!s.ws.open) return;
    if(s.active && s.hello_done) {
        std::string p = "{";
        if(!s.session_id.empty()) p += "\"session_id\":\"" + json_escape(s.session_id) + "\",";
        p += "\"type\":\"abort\",\"reason\":\"user\"}";
        s.ws.send_text(p);
    }
    if(s.enc) {
        opus_encoder_destroy(s.enc);
        s.enc = nullptr;
    }
    if(s.dec) {
        opus_decoder_destroy(s.dec);
        s.dec = nullptr;
    }
    s.spk.finish();
    s.spoke = false;
    s.active = false;
}

void shutdown() {
    abort();
    S().ws.close();
}

void invalidate() { S().ws.close(); }

}  // namespace xz
}  // namespace va
