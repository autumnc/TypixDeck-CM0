#pragma once

#include <string>

// 把当前 VT 切到 KD_GRAPHICS 并装好崩溃兜底。失败(没有控制终端)返回 false,
// 主循环照常跑 —— 那样只是看不到画面,不影响逻辑。
bool linux_console_enter_graphics();
void linux_console_restore();

// 正常退出(回启动器)之前置 true:restore 只把 fd 放掉,VT 模式/键盘模式/termios
// 一概不动,留给启动器接着用,中间不闪文字控制台。崩溃路径不看这个标志,照常还原。
void linux_console_set_handoff(bool on);

// 当前活动 VT 的设备路径(如 "/dev/tty7")。没有控制终端时(SSH 里起、runsv 服务)
// 这就是图形模式真正设上去的那个 VT。
std::string linux_console_active_tty();

// 排查用:退出时往控制台打的一行前缀。默认 "[阅读]"。
void linux_console_set_tag(const char *tag);
