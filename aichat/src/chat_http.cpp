#include "chat_http.h"

#include "json_parser.h"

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

constexpr size_t kMaxBodyBytes = 4 * 1024 * 1024;

int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

void close_pair(int p[2]) {
    if(p[0] >= 0) close(p[0]);
    if(p[1] >= 0) close(p[1]);
    p[0] = p[1] = -1;
}

std::string trimmed(const std::string &s) {
    size_t b = 0, e = s.size();
    while(b < e && (s[b] == '\n' || s[b] == '\r' || s[b] == ' ' || s[b] == '\t')) ++b;
    while(e > b && (s[e - 1] == '\n' || s[e - 1] == '\r' || s[e - 1] == ' ' || s[e - 1] == '\t')) --e;
    return s.substr(b, e - b);
}

struct CurlRun {
    bool exited = false;     // 子进程自己正常结束了
    bool timed_out = false;  // 总时长或空转超了,被我们 SIGKILL
    bool cancelled = false;  // 外部要求中止
    int exit_code = -1;
    std::string err;         // curl 的 stderr
    std::string out;         // 完整 stdout
};

// 起 curl、边读边喂 on_chunk。idle_ms < 0 表示不看空转(一次性请求用总超时就够了)。
CurlRun run_curl(std::vector<std::string> args, const std::string &body, int total_ms, int idle_ms,
                 const std::function<void(const std::string &)> &on_growth,
                 const std::function<bool()> &abort) {
    CurlRun run;

    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if(pipe(in_pipe) != 0 || pipe(out_pipe) != 0 || pipe(err_pipe) != 0) {
        run.err = std::string("pipe 失败: ") + strerror(errno);
        close_pair(in_pipe);
        close_pair(out_pipe);
        close_pair(err_pipe);
        return run;
    }
    // 只给写端设非阻塞:读端 poll 说可读之后 read 一定能拿到东西,不会堵;写端即使
    // poll 说可写,一次写多了同样会堵住,所以必须非阻塞,靠 EAGAIN 下一轮再补。
    int flags = fcntl(in_pipe[1], F_GETFL, 0);
    if(flags >= 0) fcntl(in_pipe[1], F_SETFL, flags | O_NONBLOCK);

    std::vector<char *> argv;
    argv.reserve(args.size() + 1);
    for(std::string &a : args) argv.push_back(a.data());
    argv.push_back(nullptr);

    pid_t pid = fork();
    if(pid < 0) {
        run.err = std::string("fork 失败: ") + strerror(errno);
        close_pair(in_pipe);
        close_pair(out_pipe);
        close_pair(err_pipe);
        return run;
    }

    if(pid == 0) {
        dup2(in_pipe[0], STDIN_FILENO);
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(err_pipe[1], STDERR_FILENO);
        close_pair(in_pipe);
        close_pair(out_pipe);
        close_pair(err_pipe);
        execvp("curl", argv.data());
        _exit(127);   // exec 失败;父进程按退出码 127 报「找不到 curl」
    }

    close(in_pipe[0]);
    in_pipe[0] = -1;
    close(out_pipe[1]);
    out_pipe[1] = -1;
    close(err_pipe[1]);
    err_pipe[1] = -1;

    size_t sent = 0;
    bool in_open = !body.empty();
    bool out_open = true, err_open = true;
    if(!in_open) {
        close(in_pipe[1]);
        in_pipe[1] = -1;
    }
    std::string errbuf;
    int64_t deadline = now_ms() + total_ms;
    int64_t idle_deadline = idle_ms > 0 ? now_ms() + idle_ms : 0;

    while(in_open || out_open || err_open) {
        pollfd pf[3];
        int n = 0, i_in = -1, i_out = -1, i_err = -1;
        if(in_open) {
            pf[n].fd = in_pipe[1];
            pf[n].events = POLLOUT;
            i_in = n++;
        }
        if(out_open) {
            pf[n].fd = out_pipe[0];
            pf[n].events = POLLIN;
            i_out = n++;
        }
        if(err_open) {
            pf[n].fd = err_pipe[0];
            pf[n].events = POLLIN;
            i_err = n++;
        }

        if(abort && abort()) {
            run.cancelled = true;
            break;
        }

        int64_t remain = deadline - now_ms();
        if(idle_deadline) {
            int64_t ir = idle_deadline - now_ms();
            if(ir < remain) remain = ir;
        }
        if(remain <= 0) {
            run.timed_out = true;
            break;
        }
        // 有空转看门狗时把等待切成小片,不然 poll 会一直睡到总超时才发现对方不出声了
        int slice = (int)remain;
        if(idle_deadline && slice > 500) slice = 500;
        int pr = poll(pf, (nfds_t)n, slice);
        if(pr < 0) {
            if(errno == EINTR) continue;
            break;
        }
        if(pr == 0) {
            if(idle_deadline && now_ms() >= idle_deadline) {
                run.timed_out = true;
                break;
            }
            if(now_ms() >= deadline) {
                run.timed_out = true;
                break;
            }
            continue;
        }

        if(i_in >= 0 && (pf[i_in].revents & (POLLOUT | POLLERR | POLLHUP))) {
            ssize_t w = write(in_pipe[1], body.data() + sent, body.size() - sent);
            if(w > 0) sent += (size_t)w;
            // EAGAIN 正常(内核写缓冲满了),下一轮 poll 还说可写。真错误(EPIPE 等)
            // 或写完了就收掉这端,让 curl 那边看到 EOF。
            if(sent >= body.size() ||
               (w < 0 && errno != EAGAIN && errno != EINTR && errno != EWOULDBLOCK)) {
                close(in_pipe[1]);
                in_pipe[1] = -1;
                in_open = false;
            }
        }
        if(i_out >= 0 && (pf[i_out].revents & (POLLIN | POLLERR | POLLHUP))) {
            char buf[8192];
            ssize_t r = read(out_pipe[0], buf, sizeof(buf));
            if(r > 0) {
                if(run.out.size() < kMaxBodyBytes) run.out.append(buf, (size_t)r);
                if(on_growth) on_growth(run.out);
                if(idle_deadline) idle_deadline = now_ms() + idle_ms;
            } else {
                close(out_pipe[0]);
                out_pipe[0] = -1;
                out_open = false;
            }
        }
        if(i_err >= 0 && (pf[i_err].revents & (POLLIN | POLLERR | POLLHUP))) {
            char buf[1024];
            ssize_t r = read(err_pipe[0], buf, sizeof(buf));
            if(r > 0) errbuf.append(buf, (size_t)r);
            else {
                close(err_pipe[0]);
                err_pipe[0] = -1;
                err_open = false;
            }
        }
    }

    if(run.timed_out || run.cancelled) {
        kill(pid, SIGKILL);
        while(waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
    } else {
        int status = 0;
        while(waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        if(WIFEXITED(status)) {
            run.exit_code = WEXITSTATUS(status);
            run.exited = true;
        } else {
            run.exit_code = -1;
        }
    }
    run.err = trimmed(errbuf);

    close_pair(in_pipe);
    close_pair(out_pipe);
    close_pair(err_pipe);
    return run;
}

std::vector<std::string> base_args(const std::string &method) {
    return {"curl", "-s", "-S", "--connect-timeout", "10", "-X", method,
            "-H", "User-Agent: aichat-typix/0.1"};
}

void append_headers(std::vector<std::string> &args, const std::vector<std::string> &headers) {
    for(const std::string &h : headers) {
        args.push_back("-H");
        args.push_back(h);
    }
}

void append_body(std::vector<std::string> &args, const std::string &body) {
    if(body.empty()) return;
    args.push_back("-H");
    args.push_back("Content-Type: application/json");
    args.push_back("--data-binary");
    args.push_back("@-");
}

}  // namespace

HttpResult http_request(const std::string &method, const std::string &url,
                        const std::vector<std::string> &headers, const std::string &body) {
    HttpResult res;
    if(body.size() > kMaxBodyBytes) {
        res.error = "请求体过大";
        return res;
    }

    std::vector<std::string> args = base_args(method);
    args.push_back("-m");
    args.push_back("30");
    // 正文之后紧接一个换行再跟状态码,父进程用最后一个换行切开。不用 -D 存头文件是
    // 因为那样要落一个临时文件,反过来更容易出错。
    args.push_back("-w");
    args.push_back("\n%{http_code}");
    append_body(args, body);
    append_headers(args, headers);
    args.push_back(url);

    CurlRun run = run_curl(std::move(args), body, 40000, -1, nullptr, nullptr);
    if(run.timed_out) {
        res.error = "请求超时";
        return res;
    }
    if(run.cancelled) {
        res.error = "已取消";
        return res;
    }
    if(!run.exited || run.exit_code != 0) {
        res.error = run.exit_code == 127 ? "找不到 curl 命令"
                                         : ("curl 退出码 " + std::to_string(run.exit_code));
        if(!run.err.empty()) res.error += ": " + run.err.substr(0, 120);
        return res;
    }
    size_t nl = run.out.rfind('\n');
    if(nl == std::string::npos) {
        res.error = "curl 输出无法解析";
        return res;
    }
    res.status = atoi(run.out.c_str() + nl + 1);
    res.body = run.out.substr(0, nl);
    res.ok = res.status > 0;
    if(!res.ok) res.error = "HTTP 状态码解析失败";
    return res;
}

SseResult http_stream_sse(const std::string &url, const std::vector<std::string> &headers,
                          const std::string &body, const SseCallbacks &cb) {
    SseResult res;
    if(body.size() > kMaxBodyBytes) {
        res.error = "请求体过大";
        return res;
    }

    std::vector<std::string> args = base_args("POST");
    args.push_back("-N");    // 不许 curl 攒缓冲,不然要等整段回来才吐 SSE
    args.push_back("-m");
    args.push_back("300");
    args.push_back("-w");
    args.push_back("\n@@STATUS:%{http_code}@@");
    append_body(args, body);
    append_headers(args, headers);
    args.push_back(url);

    size_t parsed = 0;
    bool saw_status = false;
    std::string raw;   // 非 data: 的行,HTTP 非 200 时正文在这儿

    auto handle_line = [&](const std::string &line) {
        // curl 的 -w 尾巴,不带换行,单独处理
        if(line.compare(0, 9, "@@STATUS:") == 0) {
            std::string code = line.substr(9);
            if(code.size() >= 2 && code.compare(code.size() - 2, 2, "@@") == 0)
                code.resize(code.size() - 2);
            res.status = atoi(code.c_str());
            saw_status = true;
            return;
        }
        if(line.compare(0, 5, "data:") == 0) {
            std::string payload = line.substr(5);
            size_t b = payload.find_first_not_of(" \t");
            payload = b == std::string::npos ? std::string() : payload.substr(b);
            if(payload.empty() || payload == "[DONE]") return;
            JsonValue v = JsonValue::parse(payload);
            if(!v.isObject()) return;
            const JsonValue &choices = v["choices"];
            if(!choices.isArray() || choices.size() == 0) return;
            const JsonValue &delta = choices[0]["delta"];
            if(!delta.isObject() || !delta.has("content")) return;
            std::string c = delta["content"].asString();
            if(c.empty()) return;
            res.text += c;
            if(cb.on_delta) cb.on_delta(c);
            return;
        }
        if(!trimmed(line).empty() && raw.size() < 4096) {
            if(!raw.empty()) raw += "\n";
            raw += line;
        }
    };

    // 每来一块新数据就把已完整的行走一遍。parsed 只推进到最后一个换行之后,
    // 半行留在缓冲里等下一次。
    auto on_growth = [&](const std::string &buf) {
        size_t pos = parsed;
        while(true) {
            size_t nl = buf.find('\n', pos);
            if(nl == std::string::npos) break;
            std::string line = buf.substr(pos, nl - pos);
            pos = nl + 1;
            if(!line.empty() && line.back() == '\r') line.pop_back();
            handle_line(line);
        }
        parsed = pos;
    };

    CurlRun run = run_curl(std::move(args), body, 300000, 60000, on_growth, cb.abort);

    // 收尾:最后一行可能没换行(正是 -w 的状态码那一行)
    if(parsed < run.out.size()) {
        std::string tail = run.out.substr(parsed);
        while(!tail.empty() && (tail.back() == '\n' || tail.back() == '\r')) tail.pop_back();
        if(!tail.empty()) {
            size_t nl = tail.find('\n');
            while(nl != std::string::npos) {
                handle_line(tail.substr(0, nl));
                tail.erase(0, nl + 1);
                nl = tail.find('\n');
            }
            if(!tail.empty()) handle_line(tail);
        }
    }

    if(run.cancelled) {
        res.cancelled = true;
        if(!res.text.empty()) res.ok = true;   // 已经吐出来的半截保留着
        return res;
    }
    if(run.timed_out) {
        res.error = "响应超时";
        if(!res.text.empty()) {
            res.ok = true;
            return res;
        }
        return res;
    }
    if(!run.exited || run.exit_code != 0) {
        res.error = run.exit_code == 127 ? "找不到 curl 命令"
                                         : ("curl 退出码 " + std::to_string(run.exit_code));
        if(!run.err.empty()) res.error += ": " + run.err.substr(0, 120);
        return res;
    }
    if(!saw_status) {
        res.error = "响应无法解析";
        return res;
    }
    if(res.status != 200) {
        std::string msg = trimmed(raw);
        if(msg.empty()) msg = "HTTP " + std::to_string(res.status);
        res.error = msg.size() > 300 ? msg.substr(0, 300) : msg;
        res.text.clear();
        return res;
    }
    res.ok = true;
    return res;
}
