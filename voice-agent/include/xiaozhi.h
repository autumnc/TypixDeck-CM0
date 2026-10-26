#pragma once

#include <cstdint>
#include <string>

namespace va {

// 小智(xiaozhi.me)那条 WebSocket 会话。
//
// 接口是**阻塞**的,一次长按 = 一次调用:daemon 的会话循环本来就是串行的(长按不可能
// 并行),所以这里不起线程,调用方线程从头跑到尾就行。
//
// 不做常驻连接是有意的:xz 服务器每 25 秒 ping 一次,而 ping 会把 WiFi 射频叫醒 ——
// 这台机器是电池供电的,常驻一条 TLS 换来的只是省掉一次握手,不划算。代价是每次长按
// 要重建 TLS(OTA 结果缓存住之后大约一两百毫秒)。为了不让人每句都等这一下,说完
// 之后连接会留着热一小会儿(见 kIdleKeepMs),紧接着说下一句就直接复用。
//
// 设备身份:OTA 的 Device-Id 用网卡 MAC,Client-Id 第一次生成后落在
// ~/.typix-voice/config/client_id。注意这是 daemon 自己的一份,和 aichat 在
// ~/.pjournal-lvgl/settings/xiaozhi_client_id 里那份是两回事 —— 服务器眼里是两台
// 设备,要激活两次。等两边需求并到一处再统一。
namespace xz {

// 启动时先打一次 OTA,把「就绪」或那 6 位激活码写进 state/,好让 launcher 不用等人
// 长按空格就能显示出来。只发 HTTPS,不建 WebSocket(建了也只能闲置着,还要被服务器
// 的 ping 一直叫醒射频)。失败时 err 里有原因,不影响长按 —— 那时候会自己再试。
bool probe(std::string &err);

// 会话进行中的一句状态,给 launcher 显示用。
struct Reply {
    bool ok = false;
    std::string error;
    std::string heard;    // 服务器识别出的话(stt)
    std::string text;     // 回复文字(tts sentence_start 拼起来)
    bool played = false;  // 语音已经在收的过程中边到边放出去了
};

// 连上 + hello + listen/start。成功之后才能 feed。
bool begin(std::string &err);

// 上行一段 16k 单声道。内部攒够 60ms 才发一帧 opus。连接没起来时把样本扣在本地
// 缓冲里(上限 kMaxBacklogSamples),等 begin 之后补发 —— 长按的前一小段不至于丢。
bool feed(const int16_t *mono16k, size_t n);

// 发 listen/stop,然后一直等到 tts stop(或超时)。
Reply finish();

// 用户中途不要了 / 出错要收摊。发一条 abort 再关连接。
void abort();

// 进程退出前收尾:关掉热着的连接。
void shutdown();

// 让下一次 begin() 强制重连(激活完、或者连接状态不对时用)。
void invalidate();

}  // namespace xz

}  // namespace va
