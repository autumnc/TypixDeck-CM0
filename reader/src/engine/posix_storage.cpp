#include "engine/posix_storage.h"

#include "file_util.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace reader {

namespace {

// EINTR 重试的完整写/读。返回实际字节数(读可以短,写必须写满)。
int32_t pread_all(int fd, uint8_t *dst, uint32_t len, uint64_t offset) {
    uint32_t done = 0;
    while(done < len) {
        const ssize_t n = ::pread(fd, dst + done, len - done, (off_t)(offset + done));
        if(n < 0) {
            if(errno == EINTR) continue;
            return -1;
        }
        if(n == 0) break;  // EOF:短读是合法的,调用方按返回值判断
        done += (uint32_t)n;
    }
    return (int32_t)done;
}

}  // namespace

// --- PosixBookSource --------------------------------------------------------

PosixBookSource::~PosixBookSource() { close(); }

void PosixBookSource::close() {
    if(fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    size_ = 0;
}

bool PosixBookSource::open(const std::string &path) {
    close();
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if(fd < 0) return false;
    struct stat st {};
    if(fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return false;
    }
    fd_ = fd;
    size_ = (uint64_t)st.st_size;
    return true;
}

int32_t PosixBookSource::readAt(uint64_t offset, void *dst, uint32_t len) {
    if(fd_ < 0) return -1;
    return pread_all(fd_, (uint8_t *)dst, len, offset);
}

// --- PosixCacheStorage ------------------------------------------------------

PosixCacheStorage::~PosixCacheStorage() { close(); }

void PosixCacheStorage::close() {
    if(write_fd_ >= 0) {
        ::close(write_fd_);
        ::unlink(write_tmp_.c_str());  // 没走完 endWrite 的写流一律丢掉
        write_fd_ = -1;
    }
    write_tmp_.clear();
    write_final_.clear();
    write_failed_ = false;
    dir_.clear();
}

bool PosixCacheStorage::open(const std::string &dir) {
    close();
    if(!ensure_dir_path(dir)) return false;
    dir_ = dir;
    return true;
}

bool PosixCacheStorage::path_for(const char *name, std::string *out) const {
    if(dir_.empty() || name == nullptr || *name == '\0') return false;
    if(std::strchr(name, '/') != nullptr) return false;
    if(std::strcmp(name, ".") == 0 || std::strcmp(name, "..") == 0) return false;
    *out = dir_ + "/" + name;
    return true;
}

bool PosixCacheStorage::exists(const char *name) {
    std::string path;
    return path_for(name, &path) && file_exists(path);
}

bool PosixCacheStorage::remove(const char *name) {
    std::string path;
    if(!path_for(name, &path)) return false;
    return ::unlink(path.c_str()) == 0;
}

int64_t PosixCacheStorage::fileSize(const char *name) {
    std::string path;
    if(!path_for(name, &path)) return -1;
    struct stat st {};
    if(stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return -1;
    return (int64_t)st.st_size;
}

int32_t PosixCacheStorage::readAt(const char *name, uint32_t offset, void *dst, uint32_t len) {
    std::string path;
    if(!path_for(name, &path)) return -1;
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if(fd < 0) return -1;
    const int32_t n = pread_all(fd, (uint8_t *)dst, len, offset);
    ::close(fd);
    return n;
}

bool PosixCacheStorage::beginWrite(const char *name) {
    if(write_fd_ >= 0) return false;  // 接口约定:一次只开一个写流
    std::string final_path;
    if(!path_for(name, &final_path)) return false;

    const std::string tmp = final_path + ".tmp";
    const int fd = ::open(tmp.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if(fd < 0) return false;

    write_fd_ = fd;
    write_tmp_ = tmp;
    write_final_ = final_path;
    write_failed_ = false;
    return true;
}

bool PosixCacheStorage::write(const void *data, uint32_t len) {
    if(write_fd_ < 0) return false;
    const uint8_t *p = (const uint8_t *)data;
    uint32_t done = 0;
    while(done < len) {
        const ssize_t n = ::write(write_fd_, p + done, len - done);
        if(n < 0) {
            if(errno == EINTR) continue;
            write_failed_ = true;
            return false;
        }
        done += (uint32_t)n;
    }
    return true;
}

bool PosixCacheStorage::endWrite() {
    if(write_fd_ < 0) return false;

    const int fd = write_fd_;
    const std::string tmp = write_tmp_;
    const std::string final_path = write_final_;
    const bool failed = write_failed_;
    write_fd_ = -1;
    write_tmp_.clear();
    write_final_.clear();
    write_failed_ = false;

    // 先把数据按进盘再 rename:否则掉电时 rename 可能已经生效、内容却还在页缓存
    // 里没落盘,恢复出来是个空文件 —— 那正是这套 tmp+rename 想避免的结果。
    const bool closed = failed ? (::close(fd), false) : (::fsync(fd) == 0 && ::close(fd) == 0);
    if(!closed) {
        ::unlink(tmp.c_str());
        return false;
    }
    if(::rename(tmp.c_str(), final_path.c_str()) != 0) {
        ::unlink(tmp.c_str());
        return false;
    }
    return true;
}

int32_t PosixCacheStorage::readBackAt(uint32_t offset, void *dst, uint32_t len) {
    if(write_fd_ < 0 || write_failed_) return -1;
    // pread 看不到还在 stdio 缓冲里的东西 —— 这里用的是裸 fd,写直接就进内核了,
    // 不需要 flush。
    return pread_all(write_fd_, (uint8_t *)dst, len, offset);
}

}  // namespace reader
