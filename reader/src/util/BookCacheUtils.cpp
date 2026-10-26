#include "util/BookCacheUtils.h"

#include <filesystem>
#include <system_error>

#include "engine/book_engine.h"
#include "settings.h"
#include "weread/shim/HalStorage.h"

bool clearBookCache(const std::string &path) {
    // 调用方传进来的多半是固件那套绝对路径(/.crosspoint/weread/...)。阅读器将来是拿
    // 真实路径开这本书的,缓存目录也按真实路径算 —— 不先 resolve 就等于去删一个根本
    // 不存在的目录。
    const std::string real = HalStorage::getInstance().resolve(path);
    const std::string dir = reader::book_cache_dir(real, g_settings.cache_dir());

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    // 目录本来就不存在(第一次读这本书)不算失败 —— 上游 Epub::clearCache 也是这个态度。
    if(ec && std::filesystem::exists(dir)) return false;
    return true;
}
