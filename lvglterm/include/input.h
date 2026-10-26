#pragma once

#include <string>

// 直接从 evdev 读键盘,不经过 tty 的键表翻译 —— TypixDeck 的键盘挂在 by-id 的 event
// 节点上,evdev 这条路拿得到完整的修饰键状态,Ctrl/Alt 组合不用去猜。
//
// 键码 → 逻辑键的翻译在 keymap.cpp(translate)。这里只管三件 keymap 看不到的事:
//   · 修饰键的状态跟踪
//   · 单独轻点左 Shift(→ LSHIFT_TAP / Ctrl 按住时 → IM_SWITCH)
//   · 长按转符号(内核自动重复的第一个 value==2 就是「按住不放」)
bool input_start(const std::string &device);

// 逗号分隔的一串设备,空串跳过。
void input_start_list(const std::string &list);

// 取一个待处理的逻辑键,取空了返回 false。主循环每圈把它抽干再喂 app_handle_key。
//
// 输入线程往队列里塞、主循环从队列里取,中间只靠一把互斥锁 —— **不能用
// lv_async_call 转交**:那个是 lv_timer_create(往链表头插)+ lv_timer_handler
// (从链表头走),同一批里连着到的两个键会按倒序执行。打字时「回车」和下一个字母
// 之间只有十几毫秒,很容易落进同一批,于是回车被排到字母后面 —— 表现出来就是
// 命令行少一个前导字符、上一条命令被多打一个尾字母。
bool input_pop_key(int &key);
