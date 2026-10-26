#pragma once

#include <cstdarg>

namespace va {

// 常驻进程没有终端:runit 会把 stderr 收进 svlogd,手工调试时重定向到文件就行。
// 所有日志走这一条,顺带保证多线程下不会把两行搅在一起。
void log_msg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

}  // namespace va
