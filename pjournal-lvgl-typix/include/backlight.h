#pragma once

#include <string>

// dm250 的背光是 /sys/class/backlight/rk28_bl,type=raw:brightness 写的就是 PWM
// 占空比本身,0..max_brightness(254)。写 0 会让背光彻底灭掉,屏幕上什么都看不见,
// 而这台机器又没有独立的亮度键可以摸回来,所以下面所有接口都把值夹到 >=1。
//
// 唯一的例外是 backlight_toggle_power():「关屏」就是它的职责,写 0 是故意的。能这么干
// 是因为它挂在 Ctrl+△ 这个组合键上,启动器的电源菜单里也有一项「关屏」;而且共用输入层
// 保证熄屏时按顶排四个键里的任意一个都会先把它点亮(见 linux_input.cpp),摸得回来。
//
// 机器上没有背光设备时(x86 上跑、或者别的机型),这些接口都安全地退化成
// false / 0 / no-op,调用方不用额外判断。
std::string backlight_device();  // 设备目录,没有则空串
bool backlight_available();
int backlight_max();             // max_brightness,不可用时 0
bool backlight_set_percent(int percent);  // 1..100,夹到 [1,max] 后写入
int backlight_current_percent();          // 当前亮度折成百分比,不可用时 0

// 开/关背光:亮着 → 写 0 真灭,并记住原来那一档;灭着 → 恢复那一档。
// 返回切换之后是不是亮着。状态只在内存里,不落盘 —— 各 app 启动时都会按设置里的
// 档位重写一遍硬件,所以切 app / 重启自然就恢复亮了。
bool backlight_toggle_power();
bool backlight_is_off();
