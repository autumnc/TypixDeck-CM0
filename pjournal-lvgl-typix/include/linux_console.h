#pragma once

#include <string>

bool linux_console_enter_graphics();
void linux_console_restore();

// exec 链交接:正常退出时不要切回文字模式、也不要写退出提示 —— 下一个进程(启动器,
// 或被 runsv 拉起来的下一份应用)立刻会用同一块显存画自己的界面,那一下文字控制台
// 就是白闪。崩溃/信号那条路不受这个开关影响:那些情况必须把控制台还回去。
void linux_console_set_handoff(bool on);

// 当前活动 VT 的设备路径(如 "/dev/tty7")。没有控制终端时(SSH 里起、systemd
// 服务)这就是图形模式真正设上去的那个 VT,键盘输入也得从同一个地方读。
std::string linux_console_active_tty();
