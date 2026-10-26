#include "engine/book_engine.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace reader {

namespace {

// 三块 arena 的上限(TypixDeck 有几百 MB,这里按「一本 1700 章的合集也够」来给)。
// 建索引时 scratch 装记录表与解压窗口,parse 装 XML 与 inflate —— 上游把这两样
// 分开正是为了让谁都不必单独覆盖两者的峰值。
constexpr size_t kBookArenaBytes = 512 * 1024;
constexpr size_t kScratchArenaBytes = 1024 * 1024;
constexpr size_t kParseArenaBytes = 1024 * 1024;

uint32_t fnv1a(const std::string &s) {
    uint32_t h = 2166136261u;
    for(unsigned char c : s) {
        h ^= (uint32_t)c;
        h *= 16777619u;
    }
    return h;
}

}  // namespace

std::string book_cache_dir(const std::string &book_path, const std::string &cache_root) {
    char name[16];
    std::snprintf(name, sizeof(name), "%08x", fnv1a(book_path));
    return cache_root + "/" + name;
}

OpenBook::~OpenBook() { close(); }

bool OpenBook::open(const std::string &path, const std::string &cache_dir) {
    close();

    if(!source_.open(path)) {
        error_ = "打不开文件:" + path;
        return false;
    }
    if(!cache_.open(cache_dir)) {
        error_ = "建不了缓存目录:" + cache_dir;
        return false;
    }

    book_buf_ = std::malloc(kBookArenaBytes);
    scratch_buf_ = std::malloc(kScratchArenaBytes);
    parse_buf_ = std::malloc(kParseArenaBytes);
    if(book_buf_ == nullptr || scratch_buf_ == nullptr || parse_buf_ == nullptr) {
        error_ = "内存不够";
        close();
        return false;
    }
    book_arena_.init(book_buf_, kBookArenaBytes);
    scratch_.init(scratch_buf_, kScratchArenaBytes);
    parse_.init(parse_buf_, kParseArenaBytes);

    catalog_.reset(new freeink::book::BookCatalog());
    if(!read_or_build_index()) {
        close();
        return false;
    }

    path_ = path;
    return true;
}

bool OpenBook::read_or_build_index() {
    using freeink::book::BookCatalog;
    using freeink::book::BookStatus;

    const BookStatus st = catalog_->open(source_, cache_, book_arena_, scratch_);
    if(st == BookStatus::Ok) return true;

    // 索引缺失、容器换过、或者半截损坏 —— 处理办法都是重建一份再打开。build()
    // 会报出真正致命的原因(不是 EPUB、加密、截断……),所以失败信息取自它。
    book_arena_.reset();
    scratch_.reset();

    const BookStatus built = BookCatalog::build(source_, cache_, scratch_, &parse_);
    if(built != BookStatus::Ok) {
        error_ = std::string("解析失败:") + freeink::book::bookStatusName(built);
        return false;
    }

    book_arena_.reset();
    scratch_.reset();
    const BookStatus again = catalog_->open(source_, cache_, book_arena_, scratch_);
    if(again != BookStatus::Ok) {
        // 刚建好的索引自己读不回来 —— 只有当 arena 尺寸量错了才会走到这。
        error_ = std::string("索引读不出来:") + freeink::book::bookStatusName(again);
        return false;
    }
    return true;
}

void OpenBook::close() {
    // 目录表里全是裸指针,指向 arena 和 source_/cache_,所以先丢目录、再放 arena、
    // 最后关文件与缓存目录。
    catalog_.reset();
    std::free(book_buf_);
    std::free(scratch_buf_);
    std::free(parse_buf_);
    book_buf_ = nullptr;
    scratch_buf_ = nullptr;
    parse_buf_ = nullptr;
    book_arena_.init(nullptr, 0);
    scratch_.init(nullptr, 0);
    parse_.init(nullptr, 0);
    source_.close();
    cache_.close();
    path_.clear();
}

BookInfo OpenBook::info() const {
    BookInfo out;
    if(!is_open()) return out;
    const freeink::book::BookMetadata &m = catalog_->metadata();
    out.title = m.title ? m.title : "";
    out.author = m.author ? m.author : "";
    out.language = m.language ? m.language : "";
    out.identifier = m.identifier ? m.identifier : "";
    out.spine_count = catalog_->spineCount();
    out.toc_count = catalog_->tocCount();
    return out;
}

bool OpenBook::spine_href(size_t index, std::string *out) const {
    if(!is_open() || out == nullptr) return false;
    char buf[512];
    if(catalog_->spineHref(index, buf, sizeof(buf)) != freeink::book::BookStatus::Ok) return false;
    *out = buf;
    return true;
}

std::vector<TocRow> OpenBook::toc() const {
    std::vector<TocRow> rows;
    if(!is_open()) return rows;

    char title[256];
    char fragment[256];
    const size_t count = catalog_->tocCount();
    rows.reserve(count);
    for(size_t i = 0; i < count; ++i) {
        freeink::book::BookCatalog::TocItem item;
        if(catalog_->tocItem(i, &item, title, sizeof(title), fragment, sizeof(fragment)) !=
           freeink::book::BookStatus::Ok) {
            continue;
        }
        TocRow row;
        row.title = title;
        row.spine_index = item.spineIndex;
        row.depth = item.depth;
        rows.push_back(std::move(row));
    }
    return rows;
}

NoteBlock OpenBook::anchor_note(size_t index, const char *fragment) {
    if(!is_open() || fragment == nullptr || fragment[0] == '\0') return NoteBlock{};
    freeink::book::ZipEntry entry;
    // entry.name 是空串没关系 —— ZipEntryReader 是按 local header 算数据偏移的,
    // 不拿这个名字去查目录(见 reader_page.cpp 里 build_chapter 的同一用法)。
    if(catalog_->spineEntry(index, &entry) != freeink::book::BookStatus::Ok) return NoteBlock{};
    return anchor_note_run(source_, entry, parse_, fragment);
}

}  // namespace reader
