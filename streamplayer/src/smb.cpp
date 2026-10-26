// SMB 共享的配置 + 挂载。真正的 mount(2) 在 root 助手 tools/sbmmount.c 里;这里只
// 负责「把助手要的参数凑齐、起它、把它的错误原样带回来」,以及列目录。
#include "smb.h"

#include "net.h"
#include "smb_options.h"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sstream>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

namespace smb {
namespace {

// 助手和 sudoers 里写的必须是同一个路径(见 scripts/install-smb-root.sh)。
constexpr const char *kHelper = "/usr/local/libexec/sbmmount";
// 挂一台连不上的机器,内核那条路能拖很久。这是后台线程,界面只显示「正在挂载…」,
// 所以给足 45s 再放弃。
constexpr int kMountTimeoutMs = 45000;
constexpr int kUmountTimeoutMs = 15000;
// 字幕后缀只有 srt/vtt:ass/ssa 那些要另一套解析,不在这次范围里。
constexpr const char *kMediaExt[] = {"mkv", "mp4", "m4v", "avi", "ts",  "m2ts", "mov", "wmv",
                                     "flv", "webm", "mpg", "mpeg", "rm", "rmvb", "vob", "mp3",
                                     "flac", "m4a", "aac", "ogg", "opus", "wav", "wma", NULL};
constexpr const char *kSubtitleExt[] = {"srt", "vtt", NULL};

long long now_ms() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

// 读 fd 到 EOF,最多等 timeout_ms;超时返回 false。走 poll 而不是裸 read:子进程要是
// 卡在网络上,裸 read 永远不返回,而这个调用虽然在后台线程,也还是要能超时。
bool read_until_eof(int fd, int timeout_ms, std::string &out) {
    const long long deadline = now_ms() + timeout_ms;
    char buf[1024];
    for(;;) {
        const long long left = deadline - now_ms();
        if(left <= 0) return false;
        struct pollfd p {};
        p.fd = fd;
        p.events = POLLIN;
        const int pr = poll(&p, 1, left > 1000 ? 1000 : (int)left);
        if(pr == 0) continue;
        if(pr < 0) {
            if(errno == EINTR) continue;
            return true;
        }
        const ssize_t n = read(fd, buf, sizeof buf);
        if(n > 0) {
            out.append(buf, (size_t)n);
            continue;
        }
        if(n == 0) return true;
        if(errno == EINTR) continue;
        return true;
    }
}

// 起子进程:stdin 喂 input,stdout+stderr 一起收。process::run_capture 的 stdin 接的是
// /dev/null,而密码只能走 stdin(进 argv 就等于在 ps 里裸奔),所以这里自己来一份。
std::string run_with_stdin(const std::vector<std::string> &args, const std::string &input,
                           int timeout_ms, int *exit_code) {
    *exit_code = -1;
    if(args.empty()) return "";

    int in[2] = {-1, -1}, out[2] = {-1, -1};
    if(pipe2(in, O_CLOEXEC) != 0) return "";
    if(pipe2(out, O_CLOEXEC) != 0) {
        close(in[0]);
        close(in[1]);
        return "";
    }

    // 四个原始 fd 都是 O_CLOEXEC,而 dup2 出来的 0/1/2 不是 —— 子进程不会多拿到别的。
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, in[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&fa, out[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&fa, out[1], STDERR_FILENO);

    std::vector<char *> argv;
    argv.reserve(args.size() + 1);
    for(const auto &arg : args) argv.push_back(const_cast<char *>(arg.c_str()));
    argv.push_back(nullptr);

    pid_t pid = -1;
    const int rc = posix_spawnp(&pid, argv[0], &fa, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    close(in[0]);
    close(out[1]);
    if(rc != 0) {
        close(in[1]);
        close(out[0]);
        return "";
    }

    // 密码很小(助手上限 1KB),管道缓冲是 64KB:一次写完再读,两边不会互等。
    // sudo 在没配 sudoers 的时候直接退出、根本不读 stdin,那样 write 会撞 EPIPE ——
    // 不能让它变成 SIGPIPE 把 app 打死。
    struct sigaction ign {}, old {};
    ign.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &ign, &old);
    size_t off = 0;
    while(off < input.size()) {
        const ssize_t w = write(in[1], input.data() + off, input.size() - off);
        if(w > 0) {
            off += (size_t)w;
            continue;
        }
        if(w < 0 && errno == EINTR) continue;
        break;
    }
    sigaction(SIGPIPE, &old, nullptr);
    close(in[1]);

    std::string body;
    const bool eof = read_until_eof(out[0], timeout_ms, body);
    close(out[0]);
    if(!eof) kill(pid, SIGKILL);

    // 收尸也要有上限:子进程可能早就把 stdout 关了(或者卡在 mount(2) 里)却一直不退出。
    int status = 0;
    const long long deadline = now_ms() + 2000;
    pid_t reaped;
    while((reaped = waitpid(pid, &status, WNOHANG)) == 0 && now_ms() < deadline) usleep(2000);
    if(reaped == 0) {
        kill(pid, SIGKILL);
        while(waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    }
    if(reaped > 0) {
        if(WIFEXITED(status)) *exit_code = WEXITSTATUS(status);
        else if(WIFSIGNALED(status)) *exit_code = 128 + WTERMSIG(status);
    }
    return body;
}

std::string first_line(const std::string &text) {
    const size_t end = text.find('\n');
    std::string line = end == std::string::npos ? text : text.substr(0, end);
    while(!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
    return line;
}

// 助手 stderr 的第一行直接当状态栏文案用,它开头那个 "sbmmount: " 在界面上是噪音
// (上下文里就这一件事会失败,不需要再点名)。
std::string clean_message(const std::string &text) {
    std::string line = first_line(text);
    const std::string prefix = "sbmmount: ";
    if(line.compare(0, prefix.size(), prefix) == 0) line.erase(0, prefix.size());
    return line;
}

std::string lower(std::string text) {
    for(char &c : text)
        if(c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return text;
}

std::string extension_of(const std::string &name) {
    const size_t dot = name.rfind('.');
    // 前导点不算扩展名:".mkv" 是个隐藏文件,不是「只有扩展名」。
    if(dot == std::string::npos || dot == 0 || dot + 1 >= name.size()) return std::string();
    return lower(name.substr(dot + 1));
}

bool extension_in(const std::string &name, const char *const *table) {
    const std::string ext = extension_of(name);
    if(ext.empty()) return false;
    for(size_t i = 0; table[i]; ++i)
        if(ext == table[i]) return true;
    return false;
}

// /proc/mounts 把字段里的空格写成 \040 这样。我们生成的挂载点不会有空格,但家目录
// 里有没有符号链接、名字里有没有怪字符不是我们能定的,所以顺手解开。
std::string unescape_mounts(const std::string &s) {
    std::string out;
    for(size_t i = 0; i < s.size(); ++i) {
        if(s[i] == '\\' && i + 3 < s.size() && s[i + 1] >= '0' && s[i + 1] <= '3') {
            const int value = (s[i + 1] - '0') * 64 + (s[i + 2] - '0') * 8 + (s[i + 3] - '0');
            out.push_back((char)value);
            i += 3;
            continue;
        }
        out.push_back(s[i]);
    }
    return out;
}

bool same_name(const Entry &a, const Entry &b) { return lower(a.name) < lower(b.name); }

}  // namespace

std::string dir_name(const std::string &host, const std::string &share) {
    std::string out;
    for(char c : host + "-" + share) {
        const unsigned char u = (unsigned char)c;
        if((u >= '0' && u <= '9') || (u >= 'a' && u <= 'z') || c == '.' || c == '_' || c == '-')
            out.push_back(c);
        else if(u >= 'A' && u <= 'Z')
            out.push_back((char)(c + 32));
        else
            out.push_back('-');
    }
    // 前导 '.' / '-' 不适合当目录名(隐藏目录、以及 ".." 那种);全分隔符时给个兜底。
    size_t start = 0;
    while(start < out.size() && (out[start] == '.' || out[start] == '-')) ++start;
    out.erase(0, start);
    if(out.empty()) return "share";
    if(out.size() > 120) out.resize(120);
    return out;
}

std::vector<std::string> mount_argv(const Share &share, const std::string &point) {
    return {"sudo", "-n", kHelper, "mount", share.host,   share.share,
            point,  share.user,  share.domain, share.vers};
}

std::set<std::string> parse_mounts(const std::string &text) {
    std::set<std::string> points;
    std::istringstream lines(text);
    std::string line;
    while(std::getline(lines, line)) {
        std::istringstream fields(line);
        std::string device, point, type;
        if(fields >> device >> point >> type) points.insert(unescape_mounts(point));
    }
    return points;
}

std::vector<Share> load() {
    std::vector<Share> shares;
    try {
        const Json root = Json::parse(c1::read_file(c1::data() + "/smb.json"));
        for(const auto &item : root.value("shares", Json::array())) {
            if(!item.is_object()) continue;
            Share s;
            s.name = item.value("name", std::string());
            s.host = item.value("host", std::string());
            s.share = item.value("share", std::string());
            s.user = item.value("user", std::string());
            s.pass = item.value("pass", std::string());
            s.domain = item.value("domain", std::string());
            s.vers = item.value("vers", std::string());
            if(s.host.empty() || s.share.empty()) continue;
            shares.push_back(std::move(s));
        }
    } catch(...) {
        return shares;
    }
    return shares;
}

bool save(const std::vector<Share> &shares) {
    Json list = Json::array();
    for(const auto &s : shares)
        list.push_back(Json{{"name", s.name}, {"host", s.host},   {"share", s.share},
                            {"user", s.user}, {"pass", s.pass},   {"domain", s.domain},
                            {"vers", s.vers}});
    try {
        c1::save_private(c1::data() + "/smb.json", Json{{"shares", list}}.dump(2));
    } catch(...) {
        return false;
    }
    return true;
}

std::string mount_root() {
    const std::string root = c1::data() + "/mnt";
    std::error_code ec;
    std::filesystem::create_directories(root, ec);
    return root;
}

std::string mount_point(const Share &share) {
    return mount_root() + "/" + dir_name(share.host, share.share);
}

bool mounted(const std::string &point) {
    std::ifstream file("/proc/mounts");
    if(!file) return false;
    std::stringstream buffer;
    buffer << file.rdbuf();
    const std::set<std::string> points = parse_mounts(buffer.str());

    // 内核记的是规范化过的路径;$HOME 里有没有符号链接不是我们能定的。
    std::error_code ec;
    const std::string real = std::filesystem::canonical(point, ec).string();
    return points.count(ec ? point : real) > 0;
}

bool validate(const Share &share, std::string *error) {
    auto reject = [error](const std::string &why) {
        if(error) *error = why;
        return false;
    };
    if(share.name.empty()) return reject("共享名称不能为空。");
    if(!smb_sane_host(share.host.c_str()))
        return reject("主机地址不合法:只能用字母数字和 . - _ : [ ]。");
    // 逗号、反斜杠是 cifs 挂载数据里的分隔符 / 转义符,斜杠会把 //host/share 拆开,
    // 所以这三个(以及单引号和控制字符)不能用。空格可以用 —— 「My Share」这种共享名
    // 很常见,而它在 mount 数据里不特殊。
    if(!smb_sane(share.share.c_str(), 255))
        return reject("共享名不合法:不能有逗号、反斜杠、斜杠、单引号或控制字符。");
    if(!smb_sane(share.user.c_str(), 255))
        return reject("用户名不合法:不能有逗号、反斜杠、斜杠、单引号或控制字符。");
    if(!share.domain.empty() && !smb_sane(share.domain.c_str(), 255))
        return reject("域不合法:不能有逗号、反斜杠、斜杠、单引号或控制字符。");
    if(!smb_version_ok(share.vers.c_str()))
        return reject("SMB 版本只能是「自动」或 1.0 / 2.0 / 2.1 / 3.0 / 3.02 / 3.1.1。");
    char escaped[SMB_MAX_PASSWORD * 2 + 1];
    if(!smb_escape_password(escaped, sizeof escaped, share.pass.c_str()))
        return reject("密码含控制字符,没法交给内核;请先改掉这个密码。");
    return true;
}

bool helper_installed() { return access(kHelper, X_OK) == 0; }

bool mount(const Share &share, std::string *error) {
    std::string why;
    if(!validate(share, &why)) {
        if(error) *error = why;
        return false;
    }
    if(!helper_installed()) {
        if(error) *error = "挂载助手没装:先在设备上跑 scripts/install-smb-root.sh(要 root)。";
        return false;
    }
    const std::string point = mount_point(share);
    std::error_code ec;
    std::filesystem::create_directories(point, ec);
    if(!std::filesystem::is_directory(point, ec)) {
        if(error) *error = "建不出挂载点:" + point;
        return false;
    }
    int code = -1;
    const std::string out =
        run_with_stdin(mount_argv(share, point), share.pass + "\n", kMountTimeoutMs, &code);
    if(code == 0) return true;
    if(error) {
        const std::string line = clean_message(out);
        *error = line.empty() ? "挂载失败(退出码 " + std::to_string(code) + ")" : line;
    }
    return false;
}

bool unmount(const std::string &point, std::string *error) {
    if(!mounted(point)) return true;  // 没挂过就别去烦 sudo
    if(!helper_installed()) {
        if(error) *error = "挂载助手没装:先在设备上跑 scripts/install-smb-root.sh(要 root)。";
        return false;
    }
    int code = -1;
    const std::string out =
        run_with_stdin({"sudo", "-n", kHelper, "umount", point}, "", kUmountTimeoutMs, &code);
    if(code == 0) return true;
    if(error) {
        const std::string line = clean_message(out);
        *error = line.empty() ? "卸载失败(退出码 " + std::to_string(code) + ")" : line;
    }
    return false;
}

std::vector<Entry> list_dir(const std::string &path) {
    namespace fs = std::filesystem;
    std::vector<Entry> dirs, files;
    std::error_code ec;
    fs::directory_iterator end;
    for(fs::directory_iterator it(path, fs::directory_options::skip_permission_denied, ec);
        !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if(name.empty() || name[0] == '.') continue;  // 隐藏项,以及 . / ..
        std::error_code item_ec;
        if(it->is_directory(item_ec)) {
            dirs.push_back({name, true});
        } else if(!item_ec && is_media(name)) {
            files.push_back({name, false});
        }
    }
    std::sort(dirs.begin(), dirs.end(), same_name);
    std::sort(files.begin(), files.end(), same_name);
    dirs.insert(dirs.end(), files.begin(), files.end());
    return dirs;
}

bool is_media(const std::string &name) { return extension_in(name, kMediaExt); }
bool is_subtitle(const std::string &name) { return extension_in(name, kSubtitleExt); }

}  // namespace smb
