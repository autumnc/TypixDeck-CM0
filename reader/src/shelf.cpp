#include "shelf.h"

#include "annotations.h"
#include "file_util.h"
#include "settings.h"
#include "stats_store.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

namespace shelf {

namespace {

constexpr size_t kMaxRecents = 40;

// 书签文件按书的路径取名。用路径的哈希而不是文件名 —— 路径里的斜杠、中文、超长
// 文件名都不该影响它,而且要挡掉两本同名不同目录的书。
std::string bookmark_file(const std::string &book_path) {
    return path_join(g_settings.bookmarks_dir(), hashed_file_name(path_normalize(book_path)));
}

int64_t now_sec() {
    time_t t = time(nullptr);
    return t > 0 ? (int64_t)t : 0;
}

std::string lower(const std::string &s) {
    std::string out = s;
    for(char &c : out)
        if(c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return out;
}

// 改名的名字:空、"."、".." 会指回目录本身,带斜杠就是想挪位置 —— 都不是改名。
bool name_ok(const std::string &name) {
    if(name.empty() || name == "." || name == "..") return false;
    return name.find('/') == std::string::npos;
}

// 目录底下的书,递归收一遍。改名之前就得收好 —— rename 之后旧路径下头就空了。
void collect_books(const std::string &dir, std::vector<std::string> &out) {
    for(const Entry &e : list(dir)) {
        if(e.is_dir) collect_books(e.path, out);
        else out.push_back(e.path);
    }
}

// 一本书在某个目录下的旁挂文件(书签那份就照这个规则取名)。改名之后路径的哈希变
// 了,不搬过去就找不回来。
std::string sidecar(const std::string &dir, const std::string &book_path) {
    return path_join(dir, hashed_file_name(path_normalize(book_path)));
}

// 把「最近在读」里那条的路径换掉 —— 不换的话改完名这本书在书架上就变回「还没读
// 过」,读到的位置白攒了。列表里没有这条就什么也不做。
void rename_recent(const std::string &old_path, const std::string &new_path) {
    const std::string file = g_settings.recent_books_path();
    const std::vector<std::vector<std::string>> rows = read_tsv(file);
    bool changed = false;
    std::vector<std::string> lines;
    lines.reserve(rows.size());
    for(const std::vector<std::string> &f : rows) {
        std::string line = f[0] == old_path ? one_line(new_path) : f[0];
        if(f[0] == old_path) changed = true;
        // 后面几个字段(章 / 偏移 / 时间 / 书名)原样抄回去,不重新解释。
        for(size_t i = 1; i < f.size(); ++i) line += "\t" + f[i];
        lines.push_back(std::move(line));
    }
    if(changed) write_tsv(file, lines);
}

}  // namespace

bool is_book(const std::string &path) {
    const std::string ext = path_ext(path);
    return ext == ".epub" || ext == ".txt";
}

std::vector<Entry> list(const std::string &dir) {
    std::vector<Entry> dirs;
    std::vector<Entry> files;
    for(const DirEntry &e : list_dir(dir, true)) {
        if(e.is_dir) {
            dirs.push_back({e.name, e.path, true, 0});
        } else if(is_book(e.path)) {
            files.push_back({e.name, e.path, false, e.size});
        }
    }
    // 名字排序不分大小写:ASCII 里大写字母在小写前面,直接按字节排会让 "Z.txt"
    // 排到 "a.txt" 前头。
    auto by_name = [](const Entry &a, const Entry &b) {
        const std::string la = lower(a.name), lb = lower(b.name);
        if(la != lb) return la < lb;
        return a.name < b.name;
    };
    std::sort(dirs.begin(), dirs.end(), by_name);
    std::sort(files.begin(), files.end(), by_name);
    dirs.insert(dirs.end(), files.begin(), files.end());
    return dirs;
}

std::vector<std::string> all_books() {
    std::vector<std::string> out;
    const std::string root = g_settings.library_dir();
    if(dir_exists(root)) collect_books(root, out);
    return out;
}

RemoveResult remove_entry(const std::string &path) {
    if(path.empty()) return RemoveResult::Failed;
    // 目录由 remove() 转成 rmdir,不递归:一个子目录里可能躺着几十本书,一次「删除」
    // 不该有那个射程。非空目录报 NotEmpty 让界面去说。
    if(remove(path.c_str()) == 0) return RemoveResult::Ok;
    // 本来就不在了(别人删的、列表是旧的)算删掉了,不是错误。
    if(errno == ENOENT) return RemoveResult::Ok;
    if(errno == ENOTEMPTY || errno == EEXIST) return RemoveResult::NotEmpty;
    return RemoveResult::Failed;
}

RenameResult rename_entry(const std::string &path, const std::string &new_name) {
    if(path.empty() || !name_ok(new_name)) return RenameResult::InvalidName;
    const bool was_dir = dir_exists(path);
    if(!was_dir && !file_exists(path)) return RenameResult::Missing;

    const std::string target = path_join(path_dirname(path), new_name);
    // 名字没变(或者大小写之外只差个斜杠)就当成了,不折腾副作用。
    if(path_normalize(target) == path_normalize(path)) return RenameResult::Ok;
    // 目标位置已经有东西了就不动 —— rename(2) 是直接盖掉的,覆水难收。
    if(file_exists(target) || dir_exists(target)) return RenameResult::Exists;

    // 目录里的书得在 rename 之前点清楚:改完名旧路径底下就什么都没有了。
    std::vector<std::string> books;
    if(was_dir) collect_books(path, books);
    else books.push_back(path);

    if(rename(path.c_str(), target.c_str()) != 0) return RenameResult::Failed;

    // 旁挂数据(书签、划线、最近在读、阅读时长)一律按书路径存,跟着搬到新路径的
    // 名字下。搬不动不再算改名失败 —— 文件已经改了,退不回去 —— 只是那一本的书
    // 签/划线会认不回来。
    const std::string norm_path = path_normalize(path);
    const std::string norm_target = path_normalize(target);
    for(const std::string &old_book : books) {
        std::string new_book = target;
        if(was_dir) {
            const std::string norm_old = path_normalize(old_book);
            if(norm_old.size() <= norm_path.size() ||
               norm_old.compare(0, norm_path.size(), norm_path) != 0)
                continue;
            new_book = norm_target + norm_old.substr(norm_path.size());
        }
        const std::string from = sidecar(g_settings.bookmarks_dir(), old_book);
        const std::string to = sidecar(g_settings.bookmarks_dir(), new_book);
        if(file_exists(from) && !file_exists(to)) rename(from.c_str(), to.c_str());
        annotations::move_book(old_book, new_book);
        rename_recent(old_book, new_book);
        stats::rename_book(old_book, new_book);
    }
    return RenameResult::Ok;
}

std::vector<Recent> recents() {
    std::vector<Recent> out;
    for(const std::vector<std::string> &f : read_tsv(g_settings.recent_books_path())) {
        Recent r;
        r.path = f[0];
        r.chapter = tsv_int(f[1]);
        r.char_offset = tsv_int(f[2]);
        r.opened = tsv_i64(f[3]);
        if(f.size() > 4) r.title = f[4];
        // 书被删了就从列表里消失 —— 留着一条点不开的记录只会让人困惑。
        if(!file_exists(r.path)) continue;
        if(r.title.empty()) r.title = path_basename(r.path);
        out.push_back(std::move(r));
    }
    return out;
}

void touch(const std::string &path, const std::string &title, int chapter, int char_offset) {
    if(path.empty()) return;
    std::vector<Recent> all = recents();
    // 同一个位置反复记(每翻一页都写一次)没有意义,时间戳也不用跟着跳。
    all.erase(std::remove_if(all.begin(), all.end(),
                             [&](const Recent &r) { return r.path == path; }),
              all.end());
    Recent r;
    r.path = path;
    r.title = title.empty() ? path_basename(path) : title;
    r.chapter = chapter;
    r.char_offset = char_offset;
    r.opened = now_sec();
    all.insert(all.begin(), std::move(r));
    if(all.size() > kMaxRecents) all.resize(kMaxRecents);

    std::vector<std::string> lines;
    lines.reserve(all.size());
    for(const Recent &e : all) {
        lines.push_back(one_line(e.path) + "\t" + std::to_string(e.chapter) + "\t" +
                        std::to_string(e.char_offset) + "\t" + std::to_string(e.opened) + "\t" +
                        one_line(e.title));
    }
    write_tsv(g_settings.recent_books_path(), lines);
}

void forget(const std::string &path) {
    std::vector<Recent> all = recents();
    const size_t before = all.size();
    all.erase(std::remove_if(all.begin(), all.end(),
                             [&](const Recent &r) { return r.path == path; }),
              all.end());
    if(all.size() == before) return;
    std::vector<std::string> lines;
    for(const Recent &e : all) {
        lines.push_back(one_line(e.path) + "\t" + std::to_string(e.chapter) + "\t" +
                        std::to_string(e.char_offset) + "\t" + std::to_string(e.opened) + "\t" +
                        one_line(e.title));
    }
    write_tsv(g_settings.recent_books_path(), lines);
}

std::vector<Bookmark> bookmarks(const std::string &book_path) {
    std::vector<Bookmark> out;
    if(book_path.empty()) return out;
    for(const std::vector<std::string> &f : read_tsv(bookmark_file(book_path))) {
        Bookmark b;
        b.chapter = tsv_int(f[0]);
        b.char_offset = tsv_int(f[1]);
        b.at = tsv_i64(f[2]);
        b.label = f.size() > 3 ? f[3] : std::string();
        out.push_back(std::move(b));
    }
    return out;
}

namespace {

void write_bookmarks(const std::string &book_path, const std::vector<Bookmark> &list) {
    std::vector<std::string> lines;
    lines.reserve(list.size());
    for(const Bookmark &b : list) {
        lines.push_back(std::to_string(b.chapter) + "\t" + std::to_string(b.char_offset) + "\t" +
                        std::to_string(b.at) + "\t" + one_line(b.label));
    }
    const std::string path = bookmark_file(book_path);
    if(lines.empty()) remove_file_if_exists(path);
    else write_tsv(path, lines);
}

}  // namespace

int add_bookmark(const std::string &book_path, int chapter, int char_offset,
                 const std::string &label) {
    if(book_path.empty()) return -1;
    std::vector<Bookmark> all = bookmarks(book_path);
    for(size_t i = 0; i < all.size(); ++i) {
        if(all[i].chapter == chapter && all[i].char_offset == char_offset) {
            all[i].label = label;
            write_bookmarks(book_path, all);
            return (int)i;
        }
    }
    Bookmark b;
    b.chapter = chapter;
    b.char_offset = char_offset;
    b.label = label;
    b.at = now_sec();
    all.push_back(std::move(b));
    write_bookmarks(book_path, all);
    return (int)all.size() - 1;
}

bool remove_bookmark(const std::string &book_path, int index) {
    std::vector<Bookmark> all = bookmarks(book_path);
    if(index < 0 || index >= (int)all.size()) return false;
    all.erase(all.begin() + index);
    write_bookmarks(book_path, all);
    return true;
}

size_t count_all_bookmarks() {
    size_t total = 0;
    for(const DirEntry &e : list_dir(g_settings.bookmarks_dir(), true)) {
        if(e.is_dir) continue;
        total += read_tsv(e.path).size();
    }
    return total;
}

}  // namespace shelf
