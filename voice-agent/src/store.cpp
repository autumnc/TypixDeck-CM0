#include "store.h"

#include <cstdlib>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace va {
namespace {

std::string home() {
    const char *h = getenv("HOME");
    return (h && *h) ? std::string(h) : std::string("/home/ywz");
}

std::string read_file(const std::string &path) {
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return std::string();
    std::string out;
    char buf[512];
    ssize_t n;
    while ((n = read(fd, buf, sizeof buf)) > 0) out.append(buf, (size_t)n);
    close(fd);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return out;
}

// write + fsync 之后才 close:launcher 可能在 daemon 写完之后**立刻**读到它(比如开机
// 挨着启动),数据还压在页缓存里的话读到的就是空的。
void write_file(const std::string &path, const std::string &value) {
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return;
    if (!value.empty()) {
        ssize_t n = write(fd, value.data(), value.size());
        (void)n;
    }
    fsync(fd);
    close(fd);
}

std::string sub_dir(const char *which) {
    const std::string dir = voice_dir() + "/" + which;
    mkdir(voice_dir().c_str(), 0755);
    mkdir(dir.c_str(), 0755);
    return dir;
}

std::string sanitize(const std::string &key) {
    // 键名是要拼进路径的,挡掉 ../ 和绝对路径,免得 launcher 那边一个手滑的键名
    // 就把文件写到别处去。
    std::string out;
    for (char c : key) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '_' || c == '-')
            out.push_back(c);
    }
    return out;
}

}  // namespace

std::string voice_dir() { return home() + "/.typix-voice"; }

std::string config_get(const std::string &key, const std::string &fallback) {
    const std::string k = sanitize(key);
    if (k.empty()) return fallback;
    const std::string v = read_file(sub_dir("config") + "/" + k);
    return v.empty() ? fallback : v;
}

void config_set(const std::string &key, const std::string &value) {
    const std::string k = sanitize(key);
    if (k.empty()) return;
    write_file(sub_dir("config") + "/" + k, value);
}

std::string state_get(const std::string &key) {
    const std::string k = sanitize(key);
    if (k.empty()) return std::string();
    return read_file(sub_dir("state") + "/" + k);
}

std::string state_path(const std::string &key) { return sub_dir("state") + "/" + sanitize(key); }

void state_set(const std::string &key, const std::string &value) {
    const std::string k = sanitize(key);
    if (k.empty()) return;
    write_file(sub_dir("state") + "/" + k, value);
}

void state_clear(const std::string &key) {
    const std::string k = sanitize(key);
    if (k.empty()) return;
    unlink((sub_dir("state") + "/" + k).c_str());
}

}  // namespace va
