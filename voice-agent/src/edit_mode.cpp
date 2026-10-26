#include "edit_mode.h"

#include "foreground.h"
#include "store.h"

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <string>

namespace va {

bool edit_mode_active() {
    const std::string s = state_get("edit_pid");
    if (s.empty()) return false;

    const long pid = strtol(s.c_str(), nullptr, 10);
    if (pid <= 0) return false;

    // 活着吗?EPERM 说明进程在、只是不是我们的,也算活着。
    if (kill((pid_t)pid, 0) != 0 && errno != EPERM) return false;

    return foreground_pid() == (pid_t)pid;
}

}  // namespace va
