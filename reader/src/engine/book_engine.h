#pragma once

// 一本打开的书:容器视图 + 缓存目录 + arena + 常驻目录表。
//
// FreeInkBook 的规矩是「谁开的 arena 谁负责活着」——目录表里的字符串和记录全都
// 指回那两块 arena,所以它们必须跟本对象同生共死,不能中途 reset。
//
// 第一次打开(或容器变了)要先建一次索引(catalog.fibc):遍历整个 ZIP 目录、
// 解析 OPF 与 TOC,慢;之后每次打开只把常驻表读回来。一本 1700 章的合集常驻
// 只要几十 KB,所以这本书在线期间一直开着是划算的。

#include "BookCatalog.h"
#include "BookTypes.h"
#include "engine/note_extract.h"
#include "engine/posix_storage.h"

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace reader {

// 目录(TOC)里的一条,字符串已经从 arena 拷出来 —— 调用方可以拿着它活过本书。
struct TocRow {
    std::string title;
    int spine_index = -1;  // 指向的正文位置;不在 spine 里给 -1
    int depth = 0;
};

struct BookInfo {
    std::string title;
    std::string author;
    std::string language;
    std::string identifier;
    size_t spine_count = 0;
    size_t toc_count = 0;
};

// 一本书独占的缓存目录。用绝对路径的 FNV-1a 做名字,挡掉改名与重名。
std::string book_cache_dir(const std::string &book_path, const std::string &cache_root);

class OpenBook {
public:
    OpenBook() = default;
    ~OpenBook();
    OpenBook(const OpenBook &) = delete;
    OpenBook &operator=(const OpenBook &) = delete;

    bool open(const std::string &path, const std::string &cache_dir);
    void close();
    bool is_open() const { return catalog_ && catalog_->isOpen(); }

    const std::string &path() const { return path_; }
    const std::string &error() const { return error_; }

    BookInfo info() const;
    // 正文顺序里第 index 项的容器内路径。
    bool spine_href(size_t index, std::string *out) const;
    std::vector<TocRow> toc() const;

    // 某一章里某个 id 锚点所在块的原文(阅读页弹脚注/校注用)。要重扫一遍那一章的
    // XHTML,但块一关上就停,不扫完;借的是 parse_ 那块 arena(排版时用,这一刻空闲)。
    NoteBlock anchor_note(size_t index, const char *fragment);

    // 后面分页/渲染/抽图那几步直接用这两样。
    freeink::book::BookCatalog &catalog() { return *catalog_; }
    freeink::book::BookSource &source() { return source_; }
    // 分页缓存也放在这本书的缓存目录里,所以渲染层要拿到同一个 storage。
    freeink::book::CacheStorage &cache() { return cache_; }

private:
    bool read_or_build_index();

    std::string path_;
    std::string error_;

    PosixBookSource source_;
    PosixCacheStorage cache_;
    // 堆上放:目录表内部有个指回自己的视图(owner_ = this),拷贝/赋值会把这个
    // 指针留成悬的 —— 干脆不给它被搬来搬去的机会。
    std::unique_ptr<freeink::book::BookCatalog> catalog_;

    void *book_buf_ = nullptr;
    void *scratch_buf_ = nullptr;
    void *parse_buf_ = nullptr;
    freeink::book::Arena book_arena_;
    freeink::book::Arena scratch_;
    freeink::book::Arena parse_;
};

}  // namespace reader
