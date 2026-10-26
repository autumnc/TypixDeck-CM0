#pragma once

// 微信读书那套库是照着固件的 HalStorage 写的(见 lib/hal/HalStorage.h),接口是
// SD 卡 + FreeRTOS 互斥锁那套。这边按同样的成员名给一份 POSIX 实现,上游一行不改。
//
// 路径映射:固件把存储卡的根当 '/',数据目录写死 /​.crosspoint/...。这边在
// resolve() 里把 /​.crosspoint 这个前缀换成 app 自己的数据目录(~/.typix-reader),
// 于是 vendored 代码里的绝对路径不用动,数据就落在我们想让它落的地方了。
//
// 另外固件那份是全局单例(宏 Storage)。这里照办。

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// open() 的访问模式标志(O_RDWR 之类)。Arduino 那边由核心的 FS.h 带进来,上游
// WeReadStore/WeReadClient 直接在 Storage.open(path, O_RDWR) 里用。
#include <fcntl.h>

class HalFile;

class HalStorage {
public:
    // 数据目录默认为 ~/.typix-reader(和 app 其余状态放一起),启动时由 app 覆盖。
    HalStorage();
    bool begin();
    bool ready() const;
    bool getSpace(uint64_t &totalBytes, uint64_t &freeBytes);

    void setDataDir(const std::string &dir);
    const std::string &dataDir() const { return dataDir_; }

    // 把固件的绝对路径换成真实路径。/.crosspoint 开头的一律重定到数据目录下,
    // 其余原样返回(调用方自己的路径本来就是真实路径)。
    std::string resolve(const std::string &path) const;

    std::string readFile(const char *path);
    bool writeFile(const char *path, const std::string &content);
    bool ensureDirectoryExists(const char *path);

    HalFile open(const char *path, int oflag = 0);
    bool mkdir(const char *path, bool pFlag = true);
    bool exists(const char *path);
    bool remove(const char *path);
    bool rename(const char *oldPath, const char *newPath);
    bool rmdir(const char *path);
    bool removeDir(const char *path);

    bool openFileForRead(const char *moduleName, const char *path, HalFile &file);
    bool openFileForRead(const char *moduleName, const std::string &path, HalFile &file);
    bool openFileForWrite(const char *moduleName, const char *path, HalFile &file);
    bool openFileForWrite(const char *moduleName, const std::string &path, HalFile &file);

    static HalStorage &getInstance() {
        static HalStorage instance;
        return instance;
    }

    // 固件用这个把一整段多步访问锁起来(SD 卡是共享的 SPI)。这边单进程单线程访问,
    // 留个空壳保持调用点不变。
    class StorageLock {
    public:
        StorageLock() = default;
        ~StorageLock() = default;
        StorageLock(const StorageLock &) = delete;
        StorageLock &operator=(const StorageLock &) = delete;
    };

private:
    std::string dataDir_;
};

#define Storage HalStorage::getInstance()

class HalFile {
    friend class HalStorage;

    struct Impl;
    std::unique_ptr<Impl> impl;

public:
    HalFile();
    ~HalFile();
    HalFile(HalFile &&);
    HalFile &operator=(HalFile &&);
    HalFile(const HalFile &) = delete;
    HalFile &operator=(const HalFile &) = delete;

    void flush();
    size_t getName(char *name, size_t len);
    size_t size();
    size_t fileSize();
    uint64_t fileSize64();
    bool seek(size_t pos);
    bool seek64(uint64_t pos);
    bool seekCur(int64_t offset);
    bool seekSet(size_t offset);
    int available() const;
    size_t position() const;
    int read(void *buf, size_t count);
    int read();  // 读一个字节,读不到返回 -1
    size_t write(const uint8_t *buf, size_t count);
    size_t write(const void *buf, size_t count);
    size_t write(uint8_t b);
    bool rename(const char *newPath);
    bool isDirectory() const;
    void rewindDirectory();
    bool close();
    HalFile openNextFile();
    bool isOpen() const;
    operator bool() const;

private:
    explicit HalFile(std::unique_ptr<Impl> i);
};
