#include "HalStorage.h"

#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <algorithm>

namespace {

// 固件里存储卡的根就是 '/'。上游手里的绝对路径有两种,在这台机器上都得挪到 app
// 自己的数据目录下:WeReadStore 的 /.crosspoint/weread(数据目录),和成品书的
// /WeRead(导出的 EPUB)。前者不挪就读写不到数据,后者不挪 preparePaths() 会去
// mkdir("/WeRead") —— 那个目录建不出来,整次下载会以 SdCard 错误收场。
// 数据按原样落在数据目录下(→ <root>/weread),成品书另收一层 <root>/WeRead:
// 导出的 EPUB 是给人看的东西,不该跟 app 自己的状态文件混在一层里。
constexpr const char *kFirmwareRoot = "/.crosspoint";

struct FirmwareRoot {
    const char *prefix;
    size_t len;
    const char *target;  // 挪过去之后挂在数据根下的哪一层("" = 直接挂根上)
};
constexpr FirmwareRoot kFirmwareRoots[] = {
    {"/.crosspoint", 12, ""},  // strlen("/.crosspoint")
    {"/WeRead", 7, "/WeRead"},
};

bool stat_path(const std::string &path, struct stat &st) {
    return ::stat(path.c_str(), &st) == 0;  // NOLINT(*-pro-type-vararg)
}

bool is_dir_path(const std::string &path) {
    struct stat st{};
    return stat_path(path, st) && S_ISDIR(st.st_mode);
}

std::string parent_of(const std::string &path) {
    const size_t slash = path.find_last_of('/');
    if(slash == std::string::npos) return ".";
    if(slash == 0) return "/";
    return path.substr(0, slash);
}

bool make_dirs(const std::string &path) {
    if(path.empty() || is_dir_path(path)) return true;
    const std::string parent = parent_of(path);
    if(!parent.empty() && parent != path && !make_dirs(parent)) return false;
    if(::mkdir(path.c_str(), 0755) == 0) return true;
    return errno == EEXIST && is_dir_path(path);
}

bool remove_tree(const std::string &path) {
    struct stat st{};
    if(!stat_path(path, st)) return false;
    if(!S_ISDIR(st.st_mode)) return ::unlink(path.c_str()) == 0;

    DIR *dir = ::opendir(path.c_str());
    if(dir == nullptr) return false;
    bool ok = true;
    while(struct dirent *ent = ::readdir(dir)) {
        const char *name = ent->d_name;
        if(strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
        if(!remove_tree(path + "/" + name)) ok = false;
    }
    ::closedir(dir);
    return ::rmdir(path.c_str()) == 0 && ok;
}

// 目录里的项一次扫完再逐个返回:调用方(clearCache)会边遍历边删,readdir 那种
// 边读边删的姿势会漏掉后面的项。
std::vector<std::string> scan_dir(const std::string &path) {
    std::vector<std::string> out;
    DIR *dir = ::opendir(path.c_str());
    if(dir == nullptr) return out;
    while(struct dirent *ent = ::readdir(dir)) {
        const char *name = ent->d_name;
        if(strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
        out.emplace_back(name);
    }
    ::closedir(dir);
    std::sort(out.begin(), out.end());
    return out;
}

}  // namespace

struct HalFile::Impl {
    FILE *f = nullptr;
    bool directory = false;
    std::string name;  // 目录项自己的名字(openNextFile() 造出来的才有)
    std::string path;  // 真实路径
    std::vector<std::string> entries;
    size_t cursor = 0;
};

HalStorage::HalStorage() = default;

bool HalStorage::begin() { return true; }

bool HalStorage::ready() const { return true; }

void HalStorage::setDataDir(const std::string &dir) {
    if(!dir.empty()) dataDir_ = dir;
}

std::string HalStorage::resolve(const std::string &path) const {
    std::string root = dataDir_;
    if(root.empty()) {
        const char *home = ::getenv("HOME");
        root = std::string(home && *home ? home : "/tmp") + "/.typix-reader";
    }
    for(const FirmwareRoot &fw : kFirmwareRoots) {
        if(path.compare(0, fw.len, fw.prefix) != 0) continue;
        if(path.size() == fw.len) return root + fw.target;
        // 只有紧跟 '/' 才算这个前缀,免得把 /.crosspointXYZ 也吃进来。
        if(path[fw.len] != '/') continue;
        return root + fw.target + path.substr(fw.len);
    }
    return path;
}

bool HalStorage::getSpace(uint64_t &totalBytes, uint64_t &freeBytes) {
    struct statvfs vfs{};
    if(::statvfs(resolve(kFirmwareRoot).c_str(), &vfs) != 0) return false;
    totalBytes = (uint64_t)vfs.f_blocks * vfs.f_frsize;
    freeBytes = (uint64_t)vfs.f_bavail * vfs.f_frsize;
    return true;
}

std::string HalStorage::readFile(const char *path) {
    HalFile file;
    if(!openFileForRead("HAL", path, file)) return {};
    std::string out;
    char buf[4096];
    for(;;) {
        const int n = file.read(buf, sizeof(buf));
        if(n <= 0) break;
        out.append(buf, (size_t)n);
    }
    return out;
}

bool HalStorage::writeFile(const char *path, const std::string &content) {
    HalFile file;
    if(!openFileForWrite("HAL", path, file)) return false;
    const bool ok = content.empty() || file.write(content.data(), content.size()) == content.size();
    file.flush();
    file.close();
    return ok;
}

bool HalStorage::ensureDirectoryExists(const char *path) { return make_dirs(resolve(path)); }

HalFile HalStorage::open(const char *path, int oflag) {
    const std::string real = resolve(path);
    auto impl = std::unique_ptr<HalFile::Impl>(new HalFile::Impl());
    impl->path = real;

    if(is_dir_path(real)) {
        impl->directory = true;
        impl->entries = scan_dir(real);
        return HalFile(std::move(impl));
    }

    // 上游只用到三种:默认(读)、O_RDWR(存在则读写)、写(走 openFileForWrite)。
    const bool wantWrite = (oflag & (O_WRONLY | O_RDWR)) != 0;
    impl->f = ::fopen(real.c_str(), wantWrite ? "r+b" : "rb");
    if(impl->f == nullptr && wantWrite) impl->f = ::fopen(real.c_str(), "w+b");
    return HalFile(std::move(impl));
}

bool HalStorage::mkdir(const char *path, bool pFlag) {
    const std::string real = resolve(path);
    return pFlag ? make_dirs(real) : (::mkdir(real.c_str(), 0755) == 0);
}

bool HalStorage::exists(const char *path) {
    struct stat st{};
    return stat_path(resolve(path), st);
}

bool HalStorage::remove(const char *path) { return ::unlink(resolve(path).c_str()) == 0; }

bool HalStorage::rename(const char *oldPath, const char *newPath) {
    return ::rename(resolve(oldPath).c_str(), resolve(newPath).c_str()) == 0;
}

bool HalStorage::rmdir(const char *path) { return ::rmdir(resolve(path).c_str()) == 0; }

bool HalStorage::removeDir(const char *path) { return remove_tree(resolve(path)); }

bool HalStorage::openFileForRead(const char *moduleName, const char *path, HalFile &file) {
    (void)moduleName;
    file = open(path, O_RDONLY);
    return file.isOpen();
}

bool HalStorage::openFileForRead(const char *moduleName, const std::string &path, HalFile &file) {
    (void)moduleName;
    file = open(path.c_str(), O_RDONLY);
    return file.isOpen();
}

bool HalStorage::openFileForWrite(const char *moduleName, const char *path, HalFile &file) {
    (void)moduleName;
    const std::string real = resolve(path);
    if(!make_dirs(parent_of(real))) return false;
    auto impl = std::unique_ptr<HalFile::Impl>(new HalFile::Impl());
    impl->path = real;
    impl->f = ::fopen(real.c_str(), "w+b");
    file = HalFile(std::move(impl));
    return file.isOpen();
}

bool HalStorage::openFileForWrite(const char *moduleName, const std::string &path, HalFile &file) {
    return openFileForWrite(moduleName, path.c_str(), file);
}

HalFile::HalFile() = default;

HalFile::HalFile(std::unique_ptr<Impl> i) : impl(std::move(i)) {}

HalFile::~HalFile() { close(); }

HalFile::HalFile(HalFile &&) = default;

HalFile &HalFile::operator=(HalFile &&) = default;

void HalFile::flush() {
    if(impl && impl->f) ::fflush(impl->f);
}

size_t HalFile::fileSize64() {
    if(!impl) return 0;
    if(impl->f) {
        struct stat st{};
        if(::fstat(::fileno(impl->f), &st) == 0) return (size_t)st.st_size;
        return 0;
    }
    struct stat st{};
    if(!stat_path(impl->path, st) || S_ISDIR(st.st_mode)) return 0;
    return (size_t)st.st_size;
}

size_t HalFile::size() { return fileSize64(); }

size_t HalFile::fileSize() { return fileSize64(); }

bool HalFile::seek(size_t pos) { return seek64(pos); }

bool HalFile::seek64(uint64_t pos) {
    if(!impl || !impl->f) return false;
    return ::fseeko(impl->f, (off_t)pos, SEEK_SET) == 0;
}

bool HalFile::seekCur(int64_t offset) {
    if(!impl || !impl->f) return false;
    return ::fseeko(impl->f, (off_t)offset, SEEK_CUR) == 0;
}

bool HalFile::seekSet(size_t offset) { return seek64(offset); }

size_t HalFile::position() const {
    if(!impl || !impl->f) return 0;
    const off_t pos = ::ftello(impl->f);
    return pos < 0 ? 0 : (size_t)pos;
}

int HalFile::available() const {
    if(!impl || !impl->f) return 0;
    const off_t pos = ::ftello(impl->f);
    struct stat st{};
    if(pos < 0 || ::fstat(::fileno(impl->f), &st) != 0) return 0;
    const off_t left = st.st_size - pos;
    if(left <= 0) return 0;
    return left > INT_MAX ? INT_MAX : (int)left;
}

int HalFile::read(void *buf, size_t count) {
    if(!impl || !impl->f || count == 0) return 0;
    return (int)::fread(buf, 1, count, impl->f);
}

int HalFile::read() {
    if(!impl || !impl->f) return -1;
    const int c = ::fgetc(impl->f);
    return c == EOF ? -1 : c;
}

size_t HalFile::write(const uint8_t *buf, size_t count) { return write((const void *)buf, count); }

size_t HalFile::write(const void *buf, size_t count) {
    if(!impl || !impl->f || count == 0) return 0;
    return ::fwrite(buf, 1, count, impl->f);
}

size_t HalFile::write(uint8_t b) { return write((const void *)&b, 1); }

size_t HalFile::getName(char *name, size_t len) {
    if(!impl || len == 0) return 0;
    const std::string &n = impl->name;
    const size_t n_copy = std::min(len - 1, n.size());
    ::memcpy(name, n.data(), n_copy);
    name[n_copy] = '\0';
    return n_copy;
}

bool HalFile::rename(const char *newPath) {
    if(!impl) return false;
    close();
    return ::rename(impl->path.c_str(), Storage.resolve(newPath).c_str()) == 0;
}

bool HalFile::isDirectory() const { return impl && impl->directory; }

void HalFile::rewindDirectory() {
    if(impl) impl->cursor = 0;
}

bool HalFile::close() {
    if(!impl) return false;
    bool ok = true;
    if(impl->f) {
        ok = ::fclose(impl->f) == 0;
        impl->f = nullptr;
    }
    impl->cursor = impl->entries.size();
    return ok;
}

HalFile HalFile::openNextFile() {
    if(!impl || !impl->directory || impl->cursor >= impl->entries.size()) return {};
    const std::string name = impl->entries[impl->cursor++];
    const std::string child = impl->path + "/" + name;

    auto next = std::unique_ptr<Impl>(new Impl());
    next->name = name;
    next->path = child;
    struct stat st{};
    if(stat_path(child, st)) {
        next->directory = S_ISDIR(st.st_mode);
        if(!next->directory) next->f = ::fopen(child.c_str(), "rb");
    }
    return HalFile(std::move(next));
}

bool HalFile::isOpen() const {
    if(!impl) return false;
    return impl->f != nullptr || impl->directory;
}

HalFile::operator bool() const { return isOpen(); }
