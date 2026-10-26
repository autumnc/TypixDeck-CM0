#pragma once

// 上游 src/util/BookCacheUtils.{h,cpp} 是一整组「书 → 缓存目录」的清理与搬迁工具,
// 依赖 Epub/Txt/Xtc/FsHelpers/RecentBooksStore/BookmarkUtil 一大片。这个工程里只有
// 一个调用点:WeReadClient 往拼好的 EPUB 里补写完章节之后,要丢掉旧内容的页面缓存
// (WeReadClient.cpp 的 clearBookCache(outputPath_))。所以只留这一个函数,其余四个
// (书名改了搬缓存/搬书签)我们这边没有调用方。
//
// ⚠ 缓存目录的算法必须和阅读器一致 —— 直接复用 book_cache_dir(),别在这边另写一份
// 哈希,否则清掉的不是读者真正会去打开的那个目录。

#include <string>

bool clearBookCache(const std::string &path);
