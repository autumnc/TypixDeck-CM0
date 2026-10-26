// typix-imed 线协议 + socket 通道的单元测试。不碰 glib、不碰 LVGL,宿主机直接跑。
//
// 通道那部分用 socketpair 起一个「假 daemon」:一端是待测的 ImeChannel,另一端在一条
// 线程里按脚本收/发。线程只在用例内活,join 之后才做断言收尾。
#include "typix_ime_channel.h"
#include "typix_ime_proto.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include <sys/socket.h>
#include <unistd.h>

using namespace typix_ime_ipc;

static std::atomic<int> g_failed{0};
static std::atomic<int> g_checks{0};
static const char *g_case = "";

#define CHECK(cond)                                                          \
    do {                                                                     \
        g_checks.fetch_add(1);                                               \
        if(!(cond)) {                                                        \
            std::fprintf(stderr, "FAIL [%s] line %d: %s\n", g_case, __LINE__, \
                         #cond);                                             \
            g_failed.fetch_add(1);                                           \
        }                                                                    \
    } while(0)

namespace {

// ---------- 编解码 ----------

void test_text_helpers() {
    g_case = "text helpers";
    CHECK(to_text(0) == "0");
    CHECK(to_text(-1) == "-1");
    CHECK(to_text(12345) == "12345");
    CHECK(text_to_long("7", -1) == 7);
    CHECK(text_to_long("-1", 99) == -1);
    CHECK(text_to_long("", 99) == 99);
    CHECK(text_to_long("abc", 99) == 99);
    CHECK(text_to_long("12x", 99) == 99);
    CHECK(text_to_long(" 12", 99) == 12);  // 前导空白照 strtol 吃掉
    CHECK(bool_text(true) == "1" && bool_text(false) == "0");
    CHECK(text_to_bool("1") && !text_to_bool("0") && !text_to_bool(""));
}

void test_op_names() {
    g_case = "op names";
    CHECK(std::strcmp(op_name(kOpKey), "KEY") == 0);
    CHECK(std::strcmp(op_name(kOpState), "STATE") == 0);
    CHECK(std::strcmp(op_name(0x7f), "?") == 0);
    CHECK(op_known(kOpHello) && op_known(kOpPush));
    CHECK(!op_known(0) && !op_known(0x7f));
}

void test_frame_roundtrip() {
    g_case = "frame roundtrip";
    // 空字段、含 '\0' 的裸字节、长字段都要能原样回来。
    std::string binary("a\0b\0c", 5);
    std::string longfield(70000, 'x');

    for(int nfields = 0; nfields <= 4; ++nfields) {
        Frame in = make_frame(kOpKey);
        if(nfields >= 1) in.fields.push_back("");
        if(nfields >= 2) in.fields.push_back(binary);
        if(nfields >= 3) in.fields.push_back(longfield);
        if(nfields >= 4) in.fields.push_back("尾");

        std::string wire = encode(in);
        Frame out;
        long used = decode(wire.data(), wire.size(), out);
        CHECK(used == (long)wire.size());
        CHECK(out.op == kOpKey);
        CHECK(out.fields == in.fields);
    }
}

void test_frame_truncated() {
    g_case = "frame truncated";
    Frame in = make_frame(kOpState, {"1", "commit", "0"});
    std::string wire = encode(in);
    // 每一个「还差至少一个字节」的前缀都必须报「不够」,不能报协议错、更不能算成解出来了。
    for(size_t n = 0; n + 1 < wire.size(); ++n) {
        Frame out;
        CHECK(decode(wire.data(), n, out) == 0);
    }
    Frame out;
    CHECK(decode(wire.data(), wire.size(), out) == (long)wire.size());
}

void test_frame_stream() {
    g_case = "frame stream";
    std::string buf = encode(make_frame(kOpKey, {"97"})) +
                      encode(make_frame(kOpBye));
    Frame a;
    long n1 = decode(buf.data(), buf.size(), a);
    CHECK(n1 > 0 && a.op == kOpKey && a.fields.size() == 1 && a.fields[0] == "97");
    Frame b;
    long n2 = decode(buf.data() + n1, buf.size() - (size_t)n1, b);
    CHECK(n2 > 0 && b.op == kOpBye && b.fields.empty());
    CHECK((size_t)(n1 + n2) == buf.size());
}

void test_frame_rejects_garbage() {
    g_case = "frame rejects garbage";
    Frame out;
    // 未知 op。
    const char unknown[] = {(char)0x7f, 0, 0, 0, 0};
    CHECK(decode(unknown, sizeof unknown, out) == -1);
    // 字段数超上限。
    std::string many = encode(make_frame(kOpKey));
    many.resize(5);
    many[0] = (char)kOpKey;
    many[1] = (char)0xff;
    many[2] = (char)0xff;
    many[3] = (char)0xff;
    many[4] = (char)0xff;
    CHECK(decode(many.data(), many.size(), out) == -1);
    // 单个字段长度超上限。
    std::string huge = encode(make_frame(kOpKey));
    huge[1] = 1;
    huge.push_back((char)0xff);
    huge.push_back((char)0xff);
    huge.push_back((char)0xff);
    huge.push_back((char)0xff);
    CHECK(decode(huge.data(), huge.size(), out) == -1);
}

void test_state_roundtrip() {
    g_case = "state roundtrip";
    ImeState in;
    in.consumed = true;
    in.commit = "上屏";
    in.connected = true;
    in.active = true;
    in.fullwidth = false;
    in.trad = true;
    in.english = false;
    in.highlight = -1;
    in.page = 3;
    in.has_next = true;
    in.schema = "雾凇拼音";
    in.preedit = "nihao";
    in.candidates = {"你好", "泥壕", ""};

    for(uint8_t op : {kOpState, kOpPush}) {
        Frame f = state_frame(in, op);
        CHECK(f.fields.size() == kStateFixedFields + in.candidates.size());
        ImeState out;
        CHECK(frame_state(f, out));
        CHECK(out.consumed == in.consumed);
        CHECK(out.commit == in.commit);
        CHECK(out.connected == in.connected);
        CHECK(out.active == in.active);
        CHECK(out.fullwidth == in.fullwidth);
        CHECK(out.trad == in.trad);
        CHECK(out.english == in.english);
        CHECK(out.highlight == in.highlight);
        CHECK(out.page == in.page);
        CHECK(out.has_next == in.has_next);
        CHECK(out.schema == in.schema);
        CHECK(out.preedit == in.preedit);
        CHECK(out.candidates == in.candidates);
        // 线上一圈也要还原。
        std::string wire = encode(f);
        Frame back;
        CHECK(decode(wire.data(), wire.size(), back) == (long)wire.size());
        ImeState out2;
        CHECK(frame_state(back, out2));
        CHECK(out2.candidates == in.candidates && out2.schema == in.schema);
    }

    g_case = "state defaults";
    ImeState empty;
    Frame f = state_frame(empty, kOpPush);
    ImeState out;
    CHECK(frame_state(f, out));
    CHECK(!out.consumed && out.commit.empty() && !out.connected && !out.active);
    CHECK(out.highlight == -1 && out.page == 1 && !out.has_next);
    CHECK(out.candidates.empty() && out.preedit.empty() && out.schema.empty());

    g_case = "state rejects";
    ImeState sink;
    CHECK(!frame_state(make_frame(kOpKey, {"1"}), sink));
    Frame short_frame = make_frame(kOpState);
    short_frame.fields.assign(kStateFixedFields - 1, std::string("0"));
    CHECK(!frame_state(short_frame, sink));
    Frame no_cands = make_frame(kOpState);
    no_cands.fields.assign(kStateFixedFields, std::string("0"));
    CHECK(frame_state(no_cands, sink));
    CHECK(sink.candidates.empty());
}

// ---------- 通道 ----------

struct Pair {
    ImeChannel client;
    ImeChannel peer;
    bool make() {
        int sv[2] = {-1, -1};
        if(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return false;
        client.adopt(sv[0]);
        peer.adopt(sv[1]);
        return true;
    }
};

void test_channel_request_response() {
    g_case = "channel request/response";
    Pair p;
    CHECK(p.make());
    std::thread daemon([&] {
        Frame req;
        if(!p.peer.recv(req, 2000)) {
            std::fprintf(stderr, "peer recv failed: %s\n", p.peer.error().c_str());
            return;
        }
        CHECK(req.op == kOpKey);
        CHECK(req.fields.size() == 1 && req.fields[0] == "97");
        ImeState st;
        st.consumed = true;
        st.commit = "你";
        st.connected = true;
        st.active = true;
        st.schema = "雾凇拼音";
        st.candidates = {"你", "泥"};
        CHECK(p.peer.send(state_frame(st, kOpState)));
    });
    Frame resp;
    bool ok = p.client.request(make_frame(kOpKey, {"97"}), kOpState, resp, nullptr, 2000);
    daemon.join();
    CHECK(ok);
    ImeState st;
    CHECK(frame_state(resp, st));
    CHECK(st.consumed && st.commit == "你" && st.active);
    CHECK(st.schema == "雾凇拼音");
    CHECK(st.candidates.size() == 2 && st.candidates[1] == "泥");
}

void test_channel_push_before_response() {
    g_case = "channel push before response";
    Pair p;
    CHECK(p.make());
    std::thread daemon([&] {
        Frame req;
        if(!p.peer.recv(req, 2000)) return;
        // 先推一条「掉线」,再回应答。客户端必须把前者当推送收下,只把后者当应答。
        ImeState lost;
        lost.connected = false;
        CHECK(p.peer.send(state_frame(lost, kOpPush)));
        ImeState st;
        st.connected = true;
        st.active = true;
        CHECK(p.peer.send(state_frame(st, kOpState)));
    });
    std::vector<ImeState> pushes;
    Frame resp;
    bool ok = p.client.request(make_frame(kOpGetState), kOpState, resp,
                               [&](const Frame &f) {
                                   ImeState s;
                                   if(frame_state(f, s)) pushes.push_back(s);
                               },
                               2000);
    daemon.join();
    CHECK(ok);
    CHECK(pushes.size() == 1);
    CHECK(pushes[0].connected == false);
    ImeState st;
    CHECK(frame_state(resp, st));
    CHECK(st.connected && st.active);
}

void test_channel_split_writes() {
    g_case = "channel split writes";
    Pair p;
    CHECK(p.make());
    std::thread daemon([&] {
        Frame req;
        if(!p.peer.recv(req, 2000)) return;
        ImeState st;
        st.connected = true;
        st.preedit = "分片到达";
        std::string wire = encode(state_frame(st, kOpState));
        // 一个字节一个字节地写,中间留缝,逼客户端把碎片拼起来。
        for(char c : wire) {
            if(::send(p.peer.fd(), &c, 1, MSG_NOSIGNAL) != 1) return;
            usleep(500);
        }
    });
    Frame resp;
    bool ok = p.client.request(make_frame(kOpGetState), kOpState, resp, nullptr, 5000);
    daemon.join();
    CHECK(ok);
    ImeState st;
    CHECK(frame_state(resp, st));
    CHECK(st.preedit == "分片到达");
}

void test_channel_timeout_keeps_connection() {
    g_case = "channel timeout keeps connection";
    Pair p;
    CHECK(p.make());
    Frame f;
    CHECK(!p.client.recv(f, 50));
    CHECK(p.client.timed_out());
    CHECK(p.client.connected());  // 只是这次没等到,连接还好着
    // 超时之后照样能收到后续的数据。
    ImeState st;
    st.connected = true;
    CHECK(p.peer.send(state_frame(st, kOpPush)));
    CHECK(p.client.recv(f, 1000));
    CHECK(f.op == kOpPush);
}

void test_channel_request_timeout_fences() {
    g_case = "channel request timeout fences";
    Pair p;
    CHECK(p.make());
    // 对方收下请求但不回:request 超时后必须把连接关掉,不然那条迟到的应答会被下一次
    // 请求当成自己的答复读走。
    Frame resp;
    CHECK(!p.client.request(make_frame(kOpKey, {"97"}), kOpState, resp, nullptr, 80));
    CHECK(p.client.timed_out());
    CHECK(!p.client.connected());
}

void test_channel_peer_close() {
    g_case = "channel peer close";
    Pair p;
    CHECK(p.make());
    p.peer.close();
    Frame f;
    CHECK(!p.client.recv(f, 1000));
    CHECK(!p.client.timed_out());
    CHECK(!p.client.connected());
    CHECK(!p.client.send(make_frame(kOpBye)));  // 已经 fence 掉了,发不出去
}

void test_channel_protocol_error_fences() {
    g_case = "channel protocol error fences";
    Pair p;
    CHECK(p.make());
    const char bad[] = {(char)0x7f, 0, 0, 0, 0};
    CHECK(::send(p.peer.fd(), bad, sizeof bad, MSG_NOSIGNAL) == (ssize_t)sizeof bad);
    Frame f;
    CHECK(!p.client.recv(f, 1000));
    CHECK(!p.client.connected());
}

void test_channel_overflow_fences() {
    g_case = "channel overflow fences";
    Pair p;
    CHECK(p.make());
    // 一个合法头 + 长度声明 200KB 的字段,然后不停地喂,让收缓冲越过上限。
    std::string head;
    head.push_back((char)kOpKey);
    head.push_back(1);
    head.push_back(0);
    head.push_back(0);
    head.push_back(0);
    head.push_back(0);
    head.push_back(0xe0);
    head.push_back(0x0d);
    head.push_back(0);
    CHECK(::send(p.peer.fd(), head.data(), head.size(), MSG_NOSIGNAL) == (ssize_t)head.size());
    std::string chunk(65536, 'z');
    Frame f;
    bool fenced = false;
    for(int i = 0; i < 40; ++i) {
        if(::send(p.peer.fd(), chunk.data(), chunk.size(), MSG_NOSIGNAL) < 0) break;
        if(!p.client.recv(f, 200)) {
            fenced = true;
            break;
        }
    }
    CHECK(fenced);
    CHECK(!p.client.connected());
}

}  // namespace

int main() {
    test_text_helpers();
    test_op_names();
    test_frame_roundtrip();
    test_frame_truncated();
    test_frame_stream();
    test_frame_rejects_garbage();
    test_state_roundtrip();

    test_channel_request_response();
    test_channel_push_before_response();
    test_channel_split_writes();
    test_channel_timeout_keeps_connection();
    test_channel_request_timeout_fences();
    test_channel_peer_close();
    test_channel_protocol_error_fences();
    test_channel_overflow_fences();

    if(g_failed.load() != 0) {
        std::fprintf(stderr, "%d/%d checks failed\n", g_failed.load(), g_checks.load());
        return 1;
    }
    std::printf("typix-ime: %d checks passed\n", g_checks.load());
    return 0;
}
