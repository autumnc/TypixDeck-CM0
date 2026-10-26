#include "annotations.h"

#include "file_util.h"
#include "settings.h"

#include <algorithm>
#include <cstdio>
#include <ctime>

namespace annotations {

namespace {

constexpr size_t kMaxNoteBytes = 2000;

// 一本书一个文件,按书的路径取名(和书签一个套路)。
std::string mark_file(const std::string &book_path) {
    return path_join(g_settings.annotations_dir(), hashed_file_name(path_normalize(book_path)));
}

int64_t now_sec() {
    time_t t = time(nullptr);
    return t > 0 ? (int64_t)t : 0;
}

// 字段顺序:章 / 起点 / 字数 / 时间 / 原文 / 笔记。
// 笔记放最后 —— 它是唯一可能被手工编辑的字段,里面有 TAB 也只是被 one_line 换成
// 空格,不会把前面的位置字段挤歪。
std::string to_line(const Mark &m) {
    return std::to_string(m.chapter) + "\t" + std::to_string(m.char_start) + "\t" +
           std::to_string(m.char_len) + "\t" + std::to_string(m.at) + "\t" +
           one_line(m.snippet) + "\t" + one_line(m.note);
}

Mark from_fields(const std::vector<std::string> &f) {
    Mark m;
    m.chapter = tsv_int(f[0]);
    m.char_start = tsv_int(f[1]);
    m.char_len = tsv_int(f[2]);
    m.at = tsv_i64(f[3]);
    if(f.size() > 4) m.snippet = f[4];
    if(f.size() > 5) m.note = f[5];
    return m;
}

void write_marks(const std::string &book_path, const std::vector<Mark> &marks) {
    std::vector<std::string> lines;
    lines.reserve(marks.size());
    for(const Mark &m : marks) lines.push_back(to_line(m));
    const std::string path = mark_file(book_path);
    if(lines.empty()) remove_file_if_exists(path);
    else write_tsv(path, lines);
}

std::string clip(const std::string &s, size_t max_bytes) {
    if(s.size() <= max_bytes) return s;
    size_t cut = max_bytes;
    // 别把一个 UTF-8 序列砍成半个 —— 往回退到引导字节。
    while(cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80) --cut;
    return s.substr(0, cut);
}

}  // namespace

std::vector<Mark> list(const std::string &book_path) {
    std::vector<Mark> out;
    if(book_path.empty()) return out;
    for(const std::vector<std::string> &f : read_tsv(mark_file(book_path)))
        out.push_back(from_fields(f));
    return out;
}

int add(const std::string &book_path, int chapter, int char_start, int char_len,
        const std::string &snippet, const std::string &note) {
    if(book_path.empty()) return -1;
    std::vector<Mark> all = list(book_path);
    for(size_t i = 0; i < all.size(); ++i) {
        if(all[i].chapter == chapter && all[i].char_start == char_start) {
            all[i].char_len = char_len;
            all[i].snippet = clip(snippet, 400);
            all[i].note = clip(note, kMaxNoteBytes);
            write_marks(book_path, all);
            return (int)i;
        }
    }
    Mark m;
    m.chapter = chapter;
    m.char_start = char_start;
    m.char_len = char_len;
    m.at = now_sec();
    m.snippet = clip(snippet, 400);
    m.note = clip(note, kMaxNoteBytes);
    all.push_back(std::move(m));
    write_marks(book_path, all);
    return (int)all.size() - 1;
}

bool set_note(const std::string &book_path, int index, const std::string &note) {
    std::vector<Mark> all = list(book_path);
    if(index < 0 || index >= (int)all.size()) return false;
    all[index].note = clip(note, kMaxNoteBytes);
    write_marks(book_path, all);
    return true;
}

bool remove(const std::string &book_path, int index) {
    std::vector<Mark> all = list(book_path);
    if(index < 0 || index >= (int)all.size()) return false;
    all.erase(all.begin() + index);
    write_marks(book_path, all);
    return true;
}

bool move_book(const std::string &old_path, const std::string &new_path) {
    if(old_path.empty() || new_path.empty()) return false;
    if(path_normalize(old_path) == path_normalize(new_path)) return true;
    const std::string from = mark_file(old_path);
    if(!file_exists(from)) return true;
    // 新路径上要是已经有划线文件了就不动它 —— 挪过去等于把原来那份盖掉。
    if(file_exists(mark_file(new_path))) return false;
    return rename(from.c_str(), mark_file(new_path).c_str()) == 0;
}

}  // namespace annotations
