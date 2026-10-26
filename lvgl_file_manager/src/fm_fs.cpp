#include "fm_fs.h"

#include "settings.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

bool ci_less(const std::string &a, const std::string &b) {
    size_t n = a.size() < b.size() ? a.size() : b.size();
    for(size_t i = 0; i < n; ++i) {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        // 只把 ASCII 字母折平;UTF-8 的高字节原样比,保证排序稳定。
        if(ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca - 'A' + 'a');
        if(cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb - 'A' + 'a');
        if(ca != cb) return ca < cb;
    }
    return a.size() < b.size();
}

std::string errno_text(const char *what) {
    return std::string(what) + ":" + strerror(errno);
}

}  // namespace

std::string fm_join(const std::string &dir, const std::string &name) {
    if(dir.empty()) return name;
    if(dir.back() == '/') return dir + name;
    return dir + "/" + name;
}

std::string fm_basename(const std::string &path) {
    if(path.empty()) return path;
    size_t end = path.size();
    while(end > 1 && path[end - 1] == '/') --end;
    size_t slash = path.rfind('/', end - 1);
    if(slash == std::string::npos) return path.substr(0, end);
    return path.substr(slash + 1, end - slash - 1);
}

std::string fm_parent(const std::string &path) {
    if(path.empty()) return "/";
    size_t end = path.size();
    while(end > 1 && path[end - 1] == '/') --end;
    size_t slash = path.rfind('/', end - 1);
    if(slash == std::string::npos || slash == 0) return "/";
    return path.substr(0, slash);
}

std::string fm_normalize(const std::string &path) {
    if(path.empty()) return path;
    std::string abs = path;
    if(abs[0] != '/') {
        char cwd[4096];
        if(!getcwd(cwd, sizeof(cwd))) return path;
        abs = std::string(cwd) + "/" + abs;
    }

    // 按 '/' 切,遇到 "." 丢、遇到 ".." 弹一层。用显式下标拼,不用 split,省一次分配。
    std::vector<std::string> parts;
    size_t i = 1;
    while(i <= abs.size()) {
        size_t j = abs.find('/', i);
        if(j == std::string::npos) j = abs.size();
        std::string seg = abs.substr(i, j - i);
        if(seg.empty() || seg == ".") {
            // 跳过
        } else if(seg == "..") {
            if(!parts.empty()) parts.pop_back();
        } else {
            parts.push_back(seg);
        }
        i = j + 1;
    }

    std::string out = "/";
    for(size_t k = 0; k < parts.size(); ++k) {
        if(k) out += "/";
        out += parts[k];
    }
    return out;
}

std::string fm_home() {
    return home_dir();
}

std::string fm_extension(const std::string &name) {
    // 从 basename 上找,免得 "/a.b/c" 被当成有扩展名。
    std::string base = fm_basename(name);
    size_t dot = base.rfind('.');
    if(dot == std::string::npos || dot == 0 || dot + 1 >= base.size()) return {};
    std::string ext = base.substr(dot + 1);
    for(char &c : ext) {
        if(c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    }
    return ext;
}

FmKind fm_kind_of(const std::string &path) {
    struct stat st {};
    if(stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) return FmKind::Dir;

    const std::string ext = fm_extension(path);
    if(ext.empty()) return FmKind::Other;

    static const char *k_images[] = {"jpg", "jpeg", "jpe", "png", "gif", "bmp",
                                     "webp", "tif", "tiff", "avif"};
    static const char *k_videos[] = {"mp4", "m4v", "mkv", "webm", "avi", "mov", "flv",
                                     "ts",  "m2ts", "mpg", "mpeg", "wmv", "3gp", "ogv"};
    static const char *k_texts[] = {
        "txt", "md",  "markdown", "json", "xml",  "csv",  "log",  "ini",  "conf", "cfg",
        "toml", "yaml", "yml",     "sh",   "bash", "zsh",  "py",   "c",    "h",    "cpp",
        "cc",  "cxx",  "hpp",      "java", "js",   "ts",   "css",  "html", "htm",  "svg",
        "go",  "rs",   "rb",       "pl",   "lua",  "sql",  "patch", "diff", "srt", "vtt",
        "desktop", "service", "rules", "list", "env", "gitignore", "editorconfig"};

    for(const char *e : k_images)
        if(ext == e) return FmKind::Image;
    for(const char *e : k_videos)
        if(ext == e) return FmKind::Video;
    for(const char *e : k_texts)
        if(ext == e) return FmKind::Text;
    return FmKind::Other;
}

bool fm_list_dir(const std::string &path, std::vector<FsEntry> &out, bool show_hidden,
                 std::string &err) {
    out.clear();
    DIR *dir = opendir(path.c_str());
    if(!dir) {
        err = errno_text("打开目录失败");
        return false;
    }

    while(struct dirent *ent = readdir(dir)) {
        std::string name = ent->d_name;
        if(name == "." || name == "..") continue;
        bool hidden = !name.empty() && name[0] == '.';
        if(hidden && !show_hidden) continue;

        FsEntry e;
        e.name = name;
        e.is_hidden = hidden;

        // lstat 而不是 stat:符号链接本身也要显示出来,断链的也不能因为 stat 失败
        // 就被整条丢掉。要不要跟进去由打开时决定。
        struct stat st {};
        std::string full = fm_join(path, name);
        if(lstat(full.c_str(), &st) == 0) {
            e.is_symlink = S_ISLNK(st.st_mode);
            e.is_dir = S_ISDIR(st.st_mode);
            e.size = (uint64_t)st.st_size;
            e.mtime = st.st_mtime;
            if(e.is_symlink) {
                struct stat target {};
                if(stat(full.c_str(), &target) == 0 && S_ISDIR(target.st_mode)) e.is_dir = true;
            }
        }
        out.push_back(std::move(e));
    }
    closedir(dir);

    std::sort(out.begin(), out.end(), [](const FsEntry &a, const FsEntry &b) {
        if(a.is_dir != b.is_dir) return a.is_dir;
        if(ci_less(a.name, b.name)) return true;
        if(ci_less(b.name, a.name)) return false;
        return a.name < b.name;
    });
    return true;
}

bool fm_is_dir(const std::string &path) {
    struct stat st {};
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool fm_exists(const std::string &path) {
    struct stat st {};
    return stat(path.c_str(), &st) == 0;
}

std::string fm_human_size(uint64_t bytes) {
    static const char *k_units[] = {"B", "K", "M", "G", "T"};
    double v = (double)bytes;
    int unit = 0;
    while(v >= 1024.0 && unit < 4) {
        v /= 1024.0;
        ++unit;
    }
    char buf[32];
    if(unit == 0) snprintf(buf, sizeof(buf), "%llu B", (unsigned long long)bytes);
    else if(v < 10.0) snprintf(buf, sizeof(buf), "%.1f %s", v, k_units[unit]);
    else snprintf(buf, sizeof(buf), "%.0f %s", v, k_units[unit]);
    return buf;
}

std::string fm_format_time(time_t t, const char *fmt) {
    if(t <= 0) return {};
    struct tm local {};
    localtime_r(&t, &local);
    char buf[64];
    if(strftime(buf, sizeof(buf), fmt, &local) == 0) return {};
    return buf;
}

bool fm_valid_name(const std::string &name) {
    if(name.empty() || name == "." || name == "..") return false;
    if(name.size() > 255) return false;
    for(char c : name) {
        if(c == '/' || c == '\0') return false;
    }
    return true;
}

bool fm_create_dir(const std::string &path, std::string &err) {
    if(mkdir(path.c_str(), 0755) != 0) {
        err = errno_text("新建文件夹失败");
        return false;
    }
    return true;
}

bool fm_create_file(const std::string &path, std::string &err) {
    // O_EXCL:重名就直接报错,不要静默截断用户已有的文件。
    int fd = open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0644);
    if(fd < 0) {
        err = errno_text("新建文件失败");
        return false;
    }
    close(fd);
    return true;
}

bool fm_rename(const std::string &from, const std::string &to, std::string &err) {
    if(rename(from.c_str(), to.c_str()) != 0) {
        err = errno_text("重命名失败");
        return false;
    }
    return true;
}

namespace {

bool remove_tree(const std::string &path, std::string &err) {
    struct stat st {};
    if(lstat(path.c_str(), &st) != 0) {
        err = errno_text("读取失败");
        return false;
    }
    if(!S_ISDIR(st.st_mode)) {
        if(unlink(path.c_str()) != 0) {
            err = errno_text("删除失败");
            return false;
        }
        return true;
    }

    DIR *dir = opendir(path.c_str());
    if(!dir) {
        err = errno_text("打开目录失败");
        return false;
    }
    while(struct dirent *ent = readdir(dir)) {
        std::string name = ent->d_name;
        if(name == "." || name == "..") continue;
        if(!remove_tree(fm_join(path, name), err)) {
            closedir(dir);
            return false;
        }
    }
    closedir(dir);

    if(rmdir(path.c_str()) != 0) {
        err = errno_text("删除目录失败");
        return false;
    }
    return true;
}

}  // namespace

bool fm_remove(const std::string &path, std::string &err) {
    // 递归删的底线:根和空路径一律拒绝。调用方的确认框挡的是手滑,这里挡的是
    // 「路径算错了」——那种情况下确认框显示的也是错的路径,拦不住人。
    if(path.empty() || path == "/" || fm_normalize(path) == "/") {
        err = "拒绝删除根目录";
        return false;
    }
    return remove_tree(path, err);
}
