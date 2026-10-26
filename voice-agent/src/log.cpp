#include "log.h"

#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <mutex>
#include <sys/time.h>

namespace va {
namespace {
std::mutex g_mu;
}

void log_msg(const char *fmt, ...) {
    char body[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(body, sizeof body, fmt, ap);
    va_end(ap);

    timeval tv {};
    gettimeofday(&tv, nullptr);
    tm tmv {};
    localtime_r(&tv.tv_sec, &tmv);

    char line[1200];
    int n = snprintf(line, sizeof line, "%02d:%02d:%02d.%03d %s\n", tmv.tm_hour, tmv.tm_min,
                     tmv.tm_sec, (int)(tv.tv_usec / 1000), body);

    std::lock_guard<std::mutex> lk(g_mu);
    if (n > 0) {
        // 单次 write:混进 svlogd 的多行日志会打断我们自己那行的时间戳前缀。
        fwrite(line, 1, (size_t)n < sizeof line ? (size_t)n : sizeof line - 1, stderr);
        fflush(stderr);
    }
}

}  // namespace va
