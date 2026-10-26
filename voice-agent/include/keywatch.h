#pragma once

#include <functional>
#include <string>

namespace va {

// 长按判定阈值。这块键盘报 EV_REP,正常情况下 value==2 的自动重复就到了;但不是所有
// 输入节点都报(顶排那几颗 Consumer 键就不报),所以另外用 poll 超时自己掐表兜底,
// 两条路都通向同一个 fired 标志,不会重复触发。和 pjournal 的判法一致。
constexpr int kHoldMs = 500;

struct KeyWatchCallbacks {
    std::function<void()> on_hold_begin;
    std::function<void()> on_hold_end;
};

// 起一条常驻线程盯空格长按。device 为空或打不开时,退回扫描 /dev/input/event*。
// 返回 false 表示两条路都没找到键盘。
bool keywatch_start(const std::string &device, KeyWatchCallbacks cb);

// 另起一条线程盯顶排 △(KEY_VOLUMEUP / 115)的长按 —— 它落在另一块节点(Consumer
// Control)上,和键盘不是同一个 fd,所以得单独一条。device 为空时按能力扫 /dev/input/event*。
// 带 Ctrl 的 △ 是「开关背光」(各 app 的共用输入层自己处理),这里不算。返回 false 表示
// 没找到那块节点 —— 不致命,空格那条照常。
bool keywatch_start_triangle(const std::string &device, KeyWatchCallbacks cb);

void keywatch_stop();

// 扫 /dev/input/event* 找一台带空格的键盘(认 KEY_SPACE + KEY_A)。找不到返回空串。
std::string keywatch_find_keyboard();

// 扫 /dev/input/event* 找顶排那几颗 Consumer 键所在的节点(认 KEY_VOLUMEUP/KEY_VOLUMEDOWN/
// KEY_BRIGHTNESSUP/KEY_BRIGHTNESSDOWN 四个都在,且没有 KEY_A)。找不到返回空串。
std::string keywatch_find_consumer();

}  // namespace va
