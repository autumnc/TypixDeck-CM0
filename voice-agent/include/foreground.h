#pragma once

#include <sys/types.h>

#include <string>

namespace va {

// 当前占着 /dev/fb0 的那个进程。exec 链下同一时刻只有一个 app 在跑,所以这就是
// 「前台 app」—— 而且比查进程名可靠:它认的是「谁在画屏」这件事本身。
// 找不到返回空串 / -1(比如启动器还没起来,或者 fb 是内核自己扫的)。
std::string foreground_app();
pid_t foreground_pid();

}  // namespace va
