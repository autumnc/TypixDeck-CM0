#include "http.h"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

constexpr int kTotalTimeoutMs = 30000;   // 父进程自己的兜底,比 curl 的 -m 宽一点
constexpr int kConnectTimeoutSec = 8;

long long now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string trimmed(const std::string &s) {
    size_t b = 0, e = s.size();
    while(b < e && (s[b] == '\n' || s[b] == '\r' || s[b] == ' ' || s[b] == '\t')) ++b;
    while(e > b && (s[e - 1] == '\n' || s[e - 1] == '\r' || s[e - 1] == ' ' || s[e - 1] == '\t')) --e;
    return s.substr(b, e - b);
}

}  // namespace

HttpResult http_get(const std::string &url, const std::vector<std::string> &headers) {
    HttpResult res;

    int out_pipe[2] = {-1, -1};   // 子 stdout → 父读(响应正文 + 状态码)
    int err_pipe[2] = {-1, -1};   // 子 stderr → 父读(curl 的报错文字)
    if(pipe(out_pipe) != 0 || pipe(err_pipe) != 0) {
        res.error = std::string("pipe 失败: ") + strerror(errno);
        if(out_pipe[0] >= 0) { close(out_pipe[0]); close(out_pipe[1]); }
        if(err_pipe[0] >= 0) { close(err_pipe[0]); close(err_pipe[1]); }
        return res;
    }

    std::vector<std::string> args = {
        "curl", "-sS", "--compressed",
        "-m", "20",
        "--connect-timeout", std::to_string(kConnectTimeoutSec),
        "-H", "User-Agent: typix-weather/1.0",
        // 正文之后紧接一个换行再跟状态码,父进程用最后一个换行切开。不用 -D 存头文件
        // 是因为那样要落一个临时文件,反过来更容易出错。
        "-w", "\n%{http_code}",
    };
    for(const std::string &h : headers) {
        args.push_back("-H");
        args.push_back(h);
    }
    args.push_back(url);

    std::vector<char *> argv;
    argv.reserve(args.size() + 1);
    for(std::string &a : args) argv.push_back(a.data());
    argv.push_back(nullptr);

    const pid_t pid = fork();
    if(pid < 0) {
        res.error = std::string("fork 失败: ") + strerror(errno);
        close(out_pipe[0]); close(out_pipe[1]);
        close(err_pipe[0]); close(err_pipe[1]);
        return res;
    }

    if(pid == 0) {
        // 子进程不读 stdin:GET 没有请求体,接 /dev/null 免得它去抢 /dev/tty。
        const int devnull = open("/dev/null", O_RDONLY);
        if(devnull >= 0) dup2(devnull, STDIN_FILENO);
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(err_pipe[1], STDERR_FILENO);
        close(out_pipe[0]); close(out_pipe[1]);
        close(err_pipe[0]); close(err_pipe[1]);
        execvp("curl", argv.data());
        _exit(127);   // exec 失败;父进程按退出码 127 报「找不到 curl」
    }

    close(out_pipe[1]);
    out_pipe[1] = -1;
    close(err_pipe[1]);
    err_pipe[1] = -1;

    bool out_open = true, err_open = true;
    std::string out, errbuf;
    bool timed_out = false;
    const long long deadline = now_ms() + kTotalTimeoutMs;

    while(out_open || err_open) {
        pollfd pf[2];
        int n = 0, i_out = -1, i_err = -1;
        if(out_open) { pf[n].fd = out_pipe[0]; pf[n].events = POLLIN; i_out = n++; }
        if(err_open) { pf[n].fd = err_pipe[0]; pf[n].events = POLLIN; i_err = n++; }

        const long long remain = deadline - now_ms();
        if(remain <= 0) { timed_out = true; break; }
        const int pr = poll(pf, (nfds_t)n, (int)remain);
        if(pr < 0) {
            if(errno == EINTR) continue;
            break;
        }
        if(pr == 0) { timed_out = true; break; }

        if(i_out >= 0 && (pf[i_out].revents & (POLLIN | POLLERR | POLLHUP))) {
            char buf[8192];
            const ssize_t r = read(out_pipe[0], buf, sizeof buf);
            if(r > 0) out.append(buf, (size_t)r);
            else { close(out_pipe[0]); out_pipe[0] = -1; out_open = false; }
        }
        if(i_err >= 0 && (pf[i_err].revents & (POLLIN | POLLERR | POLLHUP))) {
            char buf[1024];
            const ssize_t r = read(err_pipe[0], buf, sizeof buf);
            if(r > 0) errbuf.append(buf, (size_t)r);
            else { close(err_pipe[0]); err_pipe[0] = -1; err_open = false; }
        }
    }

    if(timed_out) {
        kill(pid, SIGKILL);
        while(waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
        res.error = "请求超时(网络不通?)";
    } else {
        int status = 0;
        while(waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        if(!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            res.error = code == 127 ? "找不到 curl 命令" : ("curl 退出码 " + std::to_string(code));
            const std::string e = trimmed(errbuf);
            if(!e.empty()) res.error += ": " + e.substr(0, 140);
        } else {
            const size_t nl = out.rfind('\n');
            if(nl == std::string::npos) {
                res.error = "curl 输出无法解析";
            } else {
                res.status = atoi(out.c_str() + nl + 1);
                res.body = out.substr(0, nl);
                res.ok = res.status > 0;
                if(!res.ok) res.error = "HTTP 状态码解析失败";
            }
        }
    }

    if(out_pipe[0] >= 0) close(out_pipe[0]);
    if(err_pipe[0] >= 0) close(err_pipe[0]);
    return res;
}
