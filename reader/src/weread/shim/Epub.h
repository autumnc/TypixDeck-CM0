#pragma once

// 上游的 Epub 是固件那套 EPUB + 元数据缓存(见 lib/Epub/Epub.h,近千行)。
// 微信读书那边只用它算两个路径:下载完封面覆盖图之后往哪儿放。
//
// 我们的阅读器用的是 FreeInkBook,封面直接从 EPUB 里读,不走「缓存目录里放一张
// cover.override」这套,所以这里只保留路径算法。唯一和上游不同的是上游那个构造
// 函数拿 std::move 之后的形参去算 hash(等于按空串算,所有书撞同一个目录),这边
// 按真路径算 —— 对得起这个目录名。

#include <functional>
#include <string>

class Epub {
public:
    explicit Epub(std::string filepath, const std::string &cacheDir)
        : filepath_(std::move(filepath)),
          cachePath_(cacheDir + "/epub_" + std::to_string(std::hash<std::string>{}(this->filepath_))) {}

    const std::string &getCachePath() const { return cachePath_; }
    std::string getCoverOverridePath() const { return cachePath_ + "/cover.override"; }

private:
    std::string filepath_;
    std::string cachePath_;
};
