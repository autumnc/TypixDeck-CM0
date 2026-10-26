#include "dict/dictionary.h"

#include "file_util.h"

#include <algorithm>

namespace dict {

namespace {

// 取目录里第一份该扩展名的文件。多份时按文件名排序取第一 —— 词典目录里
// 正常只有一份 mdx,排序只是为了让「有两份」这件事有确定的行为。
std::string first_with_ext(const std::string &dir, const std::string &ext) {
    std::vector<std::string> hits;
    for(const DirEntry &e : list_dir(dir)) {
        if(e.is_dir) continue;
        if(path_ext(e.name) == ext) hits.push_back(e.path);
    }
    if(hits.empty()) return std::string();
    std::sort(hits.begin(), hits.end());
    return hits.front();
}

}  // namespace

long long Dictionary::total_bytes() const {
    long long n = 0;
    if(!mdx_path.empty()) n += file_size(mdx_path);
    if(!mdd_path.empty()) n += file_size(mdd_path);
    return n;
}

Dictionary load_dictionary(const std::string &dir) {
    Dictionary d;
    d.dir = dir;
    d.name = path_basename(dir);
    d.mdx_path = first_with_ext(dir, ".mdx");
    if(d.mdx_path.empty()) return d;  // 没 mdx 的目录不是词典
    d.mdd_path = first_with_ext(dir, ".mdd");
    d.css_path = first_with_ext(dir, ".css");
    return d;
}

std::vector<Dictionary> scan_dictionaries(const std::string &root) {
    std::vector<Dictionary> out;
    if(!dir_exists(root)) return out;

    for(const DirEntry &e : list_dir(root)) {
        if(!e.is_dir) continue;
        Dictionary d = load_dictionary(e.path);
        if(!d.ok()) continue;
        out.push_back(std::move(d));
    }

    std::sort(out.begin(), out.end(),
              [](const Dictionary &a, const Dictionary &b) { return a.name < b.name; });
    return out;
}

}  // namespace dict
