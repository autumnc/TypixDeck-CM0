#pragma once

#include <string>

// TypixDeck 的背光是 /sys/class/backlight/ 下的 PWM 节点:brightness 写的就是占空比
// 本身,0..max_brightness。写 0 会让背光彻底灭掉,屏幕上什么都看不见,而这台机器
// 又没有独立的亮度键可以摸回来,所以下面所有接口都把值夹到 >=1。
//
// 机器上没有背光设备时(在 PC 上跑、或者别的机型),这些接口都安全地退化成
// false / 0 / no-op,调用方不用额外判断。
std::string backlight_device();  // 设备目录,没有则空串
bool backlight_available();
int backlight_max();             // max_brightness,不可用时 0
bool backlight_set_percent(int percent);  // 1..100,夹到 [1,max] 后写入
int backlight_current_percent();          // 当前亮度折成百分比,不可用时 0

// 按 raw 值直接写,不去夹那个下限。熄屏(空闲多久没人动)要的就是真的灭掉背光,
// 而 percent 那条路永远够不到 0。返回值表示有没有写进去(没有背光设备就是 false,
// 调用方据此知道「熄不了屏」而不是「已经熄了」)。
bool backlight_set_raw(int raw);  // 0..max,夹到 [0,max]
int backlight_raw();              // 当前 raw 值,不可用时 -1
