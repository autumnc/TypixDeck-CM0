#pragma once

#include <string>

bool linux_console_enter_graphics();
void linux_console_restore();

// 正常退出(回启动器)之前置 true:restore 只把 fd 放掉,VT 模式/键盘模式/termios
// 一概不动,留给启动器接着用,中间不闪文字控制台。崩溃路径不看这个标志,照常还原。
void linux_console_set_handoff(bool on);

// 当前活动 VT 的设备路径(如 "/dev/tty7")。没有控制终端时(SSH 里起、systemd
// 服务)这就是图形模式真正设上去的那个 VT,键盘输入也得从同一个地方读。
std::string linux_console_active_tty();
