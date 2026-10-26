#pragma once

// FreeInkBook 在 POSIX 上的存储落地。
//
// 引擎只认 BookStorage.h 里那两个纯虚接口:一个给整本容器的随机读视图,一个
// 给单本书的布局缓存目录。这里把它们接到普通文件和目录上。

#include "BookStorage.h"

#include <cstdint>
#include <string>

namespace reader {

// 容器视图(一本 EPUB 就是一个 zip 文件)。按字节整读,引擎自己在里面找 ZIP
// 目录。readAt 走 pread —— 不带文件位置状态,所以同一本书被两个线程同时读也
// 不会把对方的游标顶掉。
class PosixBookSource : public freeink::book::BookSource {
public:
    ~PosixBookSource() override;

    bool open(const std::string &path);
    void close();
    bool is_open() const { return fd_ >= 0; }

    int32_t readAt(uint64_t offset, void *dst, uint32_t len) override;
    uint64_t size() const override { return size_; }

private:
    int fd_ = -1;
    uint64_t size_ = 0;
};

// 一本书的布局缓存目录。引擎只传扁平文件名(catalog.fibc、pages-0001.bin),
// 这里仍然拦一道:带斜杠或 ".." 的名字直接拒绝,免得哪天引擎传出带路径的名字,
// 把我们写到目录外面去。
//
// 写是流式的,同一时刻只开一个写流。写完先落 ".tmp" 再 rename —— 中途掉电只会
// 留个半截 .tmp,上一份能用的缓存还是完整的。读当前写流(readBackAt)走同一个
// fd,所以写流用 O_RDWR 开,pread 不会动写游标。
class PosixCacheStorage : public freeink::book::CacheStorage {
public:
    ~PosixCacheStorage() override;

    bool open(const std::string &dir);
    // 放弃没写完的写流并忘掉目录。本类持着 fd,拷贝/赋值都不是它想要的语义,
    // 所以换目录请走 open(),别用赋值。
    void close();
    bool is_open() const { return !dir_.empty(); }

    bool exists(const char *name) override;
    bool remove(const char *name) override;
    int64_t fileSize(const char *name) override;
    int32_t readAt(const char *name, uint32_t offset, void *dst, uint32_t len) override;

    bool beginWrite(const char *name) override;
    bool write(const void *data, uint32_t len) override;
    bool endWrite() override;
    int32_t readBackAt(uint32_t offset, void *dst, uint32_t len) override;

private:
    bool path_for(const char *name, std::string *out) const;

    std::string dir_;
    int write_fd_ = -1;
    std::string write_tmp_;
    std::string write_final_;
    bool write_failed_ = false;
};

}  // namespace reader
