#pragma once

#ifdef PJOURNAL_TYPIX_IME_DIRECT_RIME
#include "rime_ime.h"
// 其他 app 的调用点都写 typix_ime() / TypixIme;直连模式下直接把这些名字
// 指到进程内的 RimeIme,app 源码一行不用改。
using TypixIme = RimeIme;
inline TypixIme &typix_ime() { return rime_ime(); }
#else

#include "typix_ime_channel.h"
#include "typix_ime_proto.h"

#include <lvgl.h>

#include <cstdint>
#include <string>
#include <vector>

// app 侧的输入法门面。方法名和签名逐个对齐原来的 Fcitx5Ime,所以换过来只是把
// `#include "fcitx5_ime.h"` 改成 `#include "typix_ime.h"`、`fcitx5_ime()` 改成
// `typix_ime()`,调用点一行都不用动。
//
// 底下不再自己连 fcitx5:那条 D-Bus 连接归常驻进程 typix-imed 独占,这边只开一条
// unix socket,一次按键 = 发一帧 + 阻塞读一帧的应答。所以 app 里没有 glib,产物还是
// 单个静态 ELF。
//
// 连不上(daemon 没起 / 还没连上 fcitx5)就退化成「没有输入法」:handle_key 恒 false、
// 各种状态是空的、不崩 —— 和原来那条降级路径的语义一样。连上之前不用管,内部那个
// lv_timer(和原来一样,begin() 里建)会带退避重试,并在两次请求之间收 daemon 推来的
// 状态变化。
class TypixIme {
public:
    using WidthFn = int (*)(const char *text);

    bool begin();
    void pump();

    bool connected() const { return _state.connected; }
    bool active() const { return _state.active && _state.connected; }
    bool composing() const { return !_state.preedit.empty() || !_state.candidates.empty(); }
    void toggle() { set_active(!_want_active); }
    void set_active(bool on);
    bool handle_key(int key, std::string &out);

    std::string composition() const { return _state.preedit; }
    const std::vector<std::string> &candidates() const { return _visible; }
    // 当前方案的显示名(雾凇拼音),给状态栏用。拿不到返回空串。名字由 daemon 从方案
    // 文件里读,这边只是照搬 —— app 不用再碰 rime 的用户目录。
    std::string schema_name() const { return _state.schema; }
    int current_page() const { return _state.page; }
    // fcitx5 的客户端 UI 只给 hasPrev/hasNext,给不出总页数,只能这么近似:还有下一页
    // 就多算一页,否则当前页就是最后一页。
    int total_pages() const { return _state.page + (_state.has_next ? 1 : 0); }
    int total_candidates() const { return (int)_state.candidates.size(); }
    int page_size() const { return _state.candidates.empty() ? 1 : (int)_state.candidates.size(); }
    void set_page_size(int) {}
    int highlight_index() const { return _state.highlight; }

    bool fullwidth() const { return _state.fullwidth; }
    bool trad() const { return _state.trad; }
    bool english() const { return _state.english; }
    void toggle_fullwidth();
    void toggle_trad();
    void toggle_english();

    // 分页权在 rime 手里(每页几个由它的 menu/page_size 定),客户端改不了也拿不到整份
    // 候选表,所以没法按宽度重排。只能按像素把这一页放不下的候选取掉,免得撑出屏幕;
    // 编号不重排,「按 3 选第 3 个」对 rime 仍然成立 —— 只是那一项看不见。裁剪依赖 app
    // 的字体度量,所以留在这一侧,daemon 只负责给「这一页全部候选」。
    void set_display_width(int px);
    void set_width_fn(WidthFn fn);

    // Ctrl+Shift:循环切 rime 方案
    bool switch_schema();

    void prev_page();
    void next_page();

private:
    static void on_timer_trampoline(lv_timer_t *);
    // 发一帧请求并等应答,成功就把整份新状态吞进镜像;返回值是「这一趟成功了吗」。
    bool exchange(uint8_t op, std::vector<std::string> fields, typix_ime_ipc::ImeState &st);
    // 同上,但调用方不关心返回的那份状态。
    bool exchange_ok(uint8_t op, std::vector<std::string> fields = {});
    void apply(const typix_ime_ipc::ImeState &st);
    void rebuild_visible();
    void on_push(const typix_ime_ipc::Frame &f);
    bool reconnect();

    lv_timer_t *_timer = nullptr;
    typix_ime_ipc::ImeChannel _chan;
    typix_ime_ipc::ImeState _state;
    // 「用户想让输入法开着」这个意图。状态本体在 daemon 那个 per-连接引擎里,daemon 一
    // 重启引擎就重建、意图也跟着没了,所以这边必须自己留一份,重连时补发(见 reconnect)。
    bool _want_active = false;
    std::vector<std::string> _visible;  // 按像素裁过的那一截(候选条真正画的)
    int _budget = 0;                    // 候选区可用像素宽(0 = 不裁)
    WidthFn _width_fn = nullptr;
    std::string _program;  // HELLO 里报给 daemon,日志用
    // 重连退避:连续失败 1s→2s→4s…最多 30s。每次重连都要走一串同步请求,失败时不该
    // 每秒重来一遍。
    int _retry_backoff = 0;
    uint32_t _next_retry_ms = 0;
};

TypixIme &typix_ime();

#endif  // PJOURNAL_TYPIX_IME_DIRECT_RIME
