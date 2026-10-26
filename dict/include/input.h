#pragma once

#include <string>

// 直接从 evdev 读键盘/摇杆/顶排 Consumer 键,不经过 tty 的键表翻译 ——
// TypixDeck 的键盘挂在 by-id 的 event 节点上,evdev 这条路拿得到完整的修饰键
// 状态,Ctrl+Space 这类组合不用像控制台模式那样靠第二条线程去补。
bool input_start(const std::string &device);

// 逗号分隔的一串设备,空串跳过。
void input_start_list(const std::string &list);
