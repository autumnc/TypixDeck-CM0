#include "foreground.h"

#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <limits.h>
#include <string>
#include <unistd.h>

namespace va {
namespace {

bool holds_fb(const char *pid) {
    const std::string dir = std::string("/proc/") + pid + "/fd";
    DIR *d = opendir(dir.c_str());
    if (!d) return false;   // 别人的进程目录读不到就跳过,不当错误
    bool found = false;
    while (dirent *e = readdir(d)) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        char buf[PATH_MAX];
        const ssize_t n = readlink((dir + "/" + e->d_name).c_str(), buf, sizeof buf - 1);
        if (n <= 0) continue;
        buf[n] = '\0';
        if (strcmp(buf, "/dev/fb0") == 0) {
            found = true;
            break;
        }
    }
    closedir(d);
    return found;
}

}  // namespace

pid_t foreground_pid() {
    DIR *d = opendir("/proc");
    if (!d) return -1;
    pid_t out = -1;
    while (dirent *e = readdir(d)) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        if (holds_fb(e->d_name)) {
            out = (pid_t)atoi(e->d_name);
            break;
        }
    }
    closedir(d);
    return out;
}

std::string foreground_app() {
    const pid_t pid = foreground_pid();
    if (pid <= 0) return std::string();

    char exe[PATH_MAX];
    const ssize_t n = readlink(("/proc/" + std::to_string((long)pid) + "/exe").c_str(), exe,
                               sizeof exe - 1);
    if (n <= 0) return std::string();
    exe[n] = '\0';
    const std::string path(exe);
    const size_t slash = path.rfind('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

}  // namespace va
