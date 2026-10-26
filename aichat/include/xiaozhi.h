#pragma once

#include <string>

// 小智(xiaozhi.me)。和别的模型不一样:它不是一个 HTTP 问答接口,而是一条常驻的
// WebSocket —— 设备先用 MAC + Client-Id 去 OTA 服务器换一个带 token 的 ws 地址
// (没绑定过就返回一个 6 位激活码,让用户去 xiaozhi.me 上把设备加上),连上之后
// 发一条 listen/detect 带 text 的消息就等于「用户说了这句话」,服务器把回复以
// tts sentence_start 的形式一段段推回来。
//
// 整条链路跑在自己的线程里,UI 只通过 xz_poll() 取事件、xz_send_text() 投喂输入。

void xz_start();
void xz_stop();
bool xz_running();

// 一句话状态,给界面顶上显示。
std::string xz_status();
bool xz_ready();     // 已连上并且握过手

struct XzOta {
    bool ok = false;        // 请求本身成功
    bool bound = false;     // 已绑定 → ws_url/token 有效
    std::string ws_url, token;
    int ws_version = 3;
    std::string code;       // 未绑定时给用户看的激活码
    std::string message;
    std::string error;
};

// 阻塞式做一次 OTA check。给设置页的「激活」按钮用。
XzOta xz_ota_check();

// 让后台线程重连(激活完成后调一次)。
void xz_reconnect();

// 投一条文字给服务器。UI 那边负责先把用户气泡和空的 AI 气泡画出来。
void xz_send_text(const std::string &text);
void xz_abort();

enum class XzEventKind { None, Status, Delta, Done, Error };
struct XzEvent {
    XzEventKind kind = XzEventKind::None;
    std::string text;
};
bool xz_poll(XzEvent &out);
