#pragma once

// 「小智」语音浮层。长按空格/顶排 △ 是常驻的 typix-voice-agent 在处理,界面这侧
// 一点都不知道 —— 不画这块浮层的话,按下去毫无动静,人分不清是叫上了还是在发呆。
// daemon 每走一步都往 ~/.typix-voice/state/phase 里写一个短词(connecting/listening/
// thinking/reply/error),空闲时清空,这里照着它画。
//
// 只读不给 daemon 回话:两边只有状态文件这一条路。理由是界面进程不常驻(启动器 exec
// 成 app 就没了),任何常驻连接都会在切 app 时断掉。
//
// 所有 app(启动器 + 12 个)共用这一份。各家把自己的 root/字体/配色/屏幕尺寸/像素缩放
// 通过 Style 传进来 —— 它们名字一样但都是各文件的 static,只能用值 + 函数指针过桥。

#include <lvgl.h>

#include <string>

namespace voice_overlay {

struct Style {
    lv_obj_t *root = nullptr;        // 挂浮层的父对象(各家的 g_root)
    const lv_font_t *font = nullptr; // 界面字体。量文字宽度、算行高都靠它
    lv_color_t bg {}, fg {}, muted {}; // 浮层底色 / 正文 / 次要文字(没有 muted 就传 fg)
    int screen_w = 0, screen_h = 0;  // 实际像素
    int bottom = 0;                  // 浮层下沿不许低于这条线(各家 chrome_bottom())
    int (*px)(int) = nullptr;        // 各家的 ui_px(字号缩放);空则按 1:1
    bool (*blocked)() = nullptr;     // 全屏模态(电源菜单/选择浮层)开着时返回 true → 先收起
};

// 每帧调(内部按 150ms 节流,自己算时间,重复调不额外开销)。
void tick(const Style &st);

// 界面把浮层连着它挂的那层一起清掉了(lv_obj_clean(root))之后调:强制当场重画
// 一遍,不等那 150ms 的节流。bilibili 那种「一按键就整片重建」的界面,不这么做
// 每按一次键浮层就要消失一小下。正常只有 tick 的界面不用调。
void sync(const Style &st);

// Esc(27)收起浮层;正文放不下一屏时 ↑(0x80)/↓(0x81) 和 k/j 上下滚。返回 true 表示
// 吃掉了这个键(滚到头也吃,免得漏给下面的 app)。收起之后会话还在走就压着不画,等它
// 结束或下一轮开始才解禁 —— 否则收起之后下一轮轮询又给画回来。滚过一次浮层就自己
// 钉住,不再被 6 秒倒计时收掉,要收得按 Esc。
bool handle_key(int key);

// app 重建界面(清空 root)后调,把内部状态清干净。
void reset();

// 浮层当前的高度(没挂着时 0)。顶排 ◯/⬠ 的背光浮层也钉在底边,靠它往上让一让。
int height();

// 把浮层重新抬到最上层。浮层挂在稳定的 root 上、而界面整层重建(删掉内容层再建一个
// 新的)时,新的层会盖在它上面 —— reader/dict 那种「每帧重建 g_layer」的界面,画完
// 内容要调一次这个。没挂着就什么都不做。挂在自己会被清空的那层上的 app 不用调。
void raise();

// daemon 写在 state/ 下的一个键(已去过首尾空白)。空串 = 没这个文件/内容为空。
// 启动器的小智状态页也用它读 status/activation_code/mcp。
std::string state(const std::string &key);

// pid 文件里的进程还在不在。光看文件不够(kill -9 不会清),所以要查 /proc。
bool daemon_alive();

}  // namespace voice_overlay
