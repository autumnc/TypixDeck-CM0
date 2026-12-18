#include "typix_ime.h"

#ifndef PJOURNAL_TYPIX_IME_DIRECT_RIME

#include <cstdio>
#include <utility>

namespace {

using typix_ime_ipc::Frame;
using typix_ime_ipc::ImeState;

// 一次按键/一个开关的往返上界。原来那条 D-Bus 路上,单次 ProcessKeyEvent 的超时就是
// 3s,这里留点余量把本地往返和 daemon 侧那一下都算进去。压着 lv_lock 跑,所以别往大
// 了调 —— 和原来一样,daemon 卡住时这一下就是主线程停顿时长。
constexpr int kRequestTimeoutMs = 5000;
// 重连那几帧用短超时:失败要尽快让出去,别在「daemon 不在」时把每圈主循环拖满。
constexpr int kConnectTimeoutMs = 1200;

// 读 /proc/self/comm 当程序名。daemon 只拿它写日志,拿不到就算了。
std::string program_name() {
    FILE *f = fopen("/proc/self/comm", "r");
    if(!f) return "app";
    char buf[128] = {0};
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    std::string s(buf, n);
    while(!s.empty() && (s.back() == '\n' || s.back() == ' ')) s.pop_back();
    return s.empty() ? std::string("app") : s;
}

}  // namespace

TypixIme &typix_ime() {
    static TypixIme inst;
    return inst;
}

bool TypixIme::begin() {
    // 兜底定时器先建:重连失败时后面每个 return 都会直接跳出去,定时器留在最后建就
    // 永远没人重试了。
    if(!_timer) _timer = lv_timer_create(&TypixIme::on_timer_trampoline, 100, nullptr);
    if(_chan.connected()) return true;
    if(_program.empty()) _program = program_name();
    return reconnect();
}

void TypixIme::on_timer_trampoline(lv_timer_t *) { typix_ime().pump(); }

// 兜底:主循环之外的变化(daemon 掉线、daemon 比 app 起得晚、daemon 推来的状态)
// 靠这个定时器收。连不上就退避,别每圈都去敲一次 socket。
void TypixIme::pump() {
    // 先把已经排队的推送消化掉。0 超时 = 不等,有就收没有就走。
    Frame f;
    while(_chan.connected() && _chan.recv(f, 0)) {
        if(f.op == typix_ime_ipc::kOpPush) on_push(f);
    }
    if(_chan.connected()) {
        _retry_backoff = 0;
        _next_retry_ms = 0;
        // 连上之后定时器退回 1 秒:它的活只剩「发现掉线」和收推送了。
        if(_timer) lv_timer_set_period(_timer, 1000);
        return;
    }
    if(_timer) lv_timer_set_period(_timer, 100);
    uint32_t now = lv_tick_get();
    if(_next_retry_ms != 0 && (int32_t)(now - _next_retry_ms) < 0) return;
    if(reconnect()) {
        _retry_backoff = 0;
        _next_retry_ms = 0;
        return;
    }
    int ms = _retry_backoff > 0 ? _retry_backoff * 2 : 1000;
    if(ms > 30000) ms = 30000;
    _retry_backoff = ms;
    _next_retry_ms = now + (uint32_t)ms;
}

bool TypixIme::reconnect() {
    if(_program.empty()) _program = program_name();
    if(!_chan.connect()) return false;
    // HELLO 只是给 daemon 日志留个名字。它不该有应答,发不出去也无所谓 —— 下一帧就
    // 知道行不行了。
    _chan.send(typix_ime_ipc::make_frame(typix_ime_ipc::kOpHello, {_program}));
    Frame resp;
    if(!_chan.request(typix_ime_ipc::make_frame(typix_ime_ipc::kOpGetState), typix_ime_ipc::kOpState,
                      resp, nullptr, kConnectTimeoutMs))
        return false;
    ImeState st;
    if(!typix_ime_ipc::frame_state(resp, st)) return false;
    apply(st);
    // daemon 重启 = 这个连接的引擎跟着重建,「输入法开着」是引擎侧的状态,一并没了。没
    // 这一步的话:正开着输入法打字时 daemon 一重启,后面打的拼音全变裸字母,得退出编辑器
    // 再进一次才恢复。用户意图留在 _want_active 里,这里补一次。
    if(_want_active != st.active)
        exchange_ok(typix_ime_ipc::kOpSetActive, {typix_ime_ipc::bool_text(_want_active)});
    return true;
}

bool TypixIme::exchange(uint8_t op, std::vector<std::string> fields, ImeState &st) {
    if(!_chan.connected()) return false;
    Frame resp;
    bool ok = _chan.request(typix_ime_ipc::make_frame(op, std::move(fields)),
                            typix_ime_ipc::kOpState, resp,
                            [this](const Frame &p) { on_push(p); }, kRequestTimeoutMs);
    if(!ok) return false;
    if(!typix_ime_ipc::frame_state(resp, st)) return false;
    apply(st);
    return true;
}

bool TypixIme::exchange_ok(uint8_t op, std::vector<std::string> fields) {
    ImeState st;
    return exchange(op, std::move(fields), st);
}

void TypixIme::apply(const ImeState &st) {
    _state = st;
    rebuild_visible();
}

void TypixIme::on_push(const Frame &f) {
    ImeState st;
    if(!typix_ime_ipc::frame_state(f, st)) return;
    // 推送只带「要长期镜像的状态」。commit 是跟着某次按键的应答走的,daemon 推的时候
    // 不带,这里也就不用管 —— 照抄整份即可。
    apply(st);
}

// 把这一页候选裁到 _budget 像素以内。量宽方式和 app 的候选条排版对齐:每项画成
// " 编号.候选",编号用的是本页里的原序号,裁了也不重排。
void TypixIme::rebuild_visible() {
    _visible.clear();
    if(_budget <= 0 || !_width_fn) {
        _visible = _state.candidates;
        return;
    }
    int used = 0;
    for(size_t i = 0; i < _state.candidates.size(); ++i) {
        std::string part = " " + std::to_string((int)i + 1) + "." + _state.candidates[i];
        int w = _width_fn(part.c_str());
        if(i > 0 && used + w > _budget) break;
        used += w;
        _visible.push_back(_state.candidates[i]);
    }
}

void TypixIme::set_display_width(int px) {
    _budget = px;
    rebuild_visible();
}

void TypixIme::set_width_fn(WidthFn fn) {
    _width_fn = fn;
    rebuild_visible();
}

void TypixIme::set_active(bool on) {
    _want_active = on;
    if(!_chan.connected()) return;   // 连上时由 reconnect() 补发
    if(_state.active == on) return;
    exchange_ok(typix_ime_ipc::kOpSetActive, {typix_ime_ipc::bool_text(on)});
}

bool TypixIme::handle_key(int key, std::string &out) {
    out.clear();
    if(!active()) return false;
    // 「没组字时的退格还给编辑器」和「组字时 Home/End 翻页」的判定都在 daemon 侧的引擎
    // 里(那边才知道组字状态),这边只管把键送过去、把结果拿回来。
    ImeState st;
    if(!exchange(typix_ime_ipc::kOpKey, {typix_ime_ipc::to_text(key)}, st)) return false;
    out = st.commit;
    return st.consumed || !out.empty();
}

void TypixIme::toggle_fullwidth() { exchange_ok(typix_ime_ipc::kOpToggleFullwidth); }
void TypixIme::toggle_trad() { exchange_ok(typix_ime_ipc::kOpToggleTrad); }
void TypixIme::toggle_english() { exchange_ok(typix_ime_ipc::kOpToggleEnglish); }

bool TypixIme::switch_schema() {
    ImeState st;
    if(!exchange(typix_ime_ipc::kOpSwitchSchema, {}, st)) return false;
    return st.consumed;
}

void TypixIme::prev_page() { exchange_ok(typix_ime_ipc::kOpPageUp); }
void TypixIme::next_page() { exchange_ok(typix_ime_ipc::kOpPageDown); }

#endif  // PJOURNAL_TYPIX_IME_DIRECT_RIME
