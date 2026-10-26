#pragma once

#include <cstdint>
#include <string>
#include <vector>

// 本地书架的数据层:目录扫描、最近在读、书签。不带界面,host 侧能直接测。
//
// 位置一律记「章 + 章内字符偏移」而不是页码 —— 页码只在某一份分页缓存里成立,
// 换个字号就全变了,而字符偏移在重排之后还能用 pageForChar() 找回原处。
namespace shelf {

struct Entry {
    std::string name;
    std::string path;
    bool is_dir = false;
    int64_t size = 0;
};

// 认不认这本书。现在只收 EPUB 和 TXT。
bool is_book(const std::string &path);

// 列一个目录里的书架条目:子目录在前,然后是书,各自按名字排(不分大小写)。
// 别的文件不列 —— 书库里混着的封面图、说明文字没必要占屏。
std::vector<Entry> list(const std::string &dir);

// 书库里的书全收一遍,子目录也翻。list() 只管一层,而「笔记」那一屏要按书找划线 ——
// 划线的文件是按书路径的哈希取名的,认不回来,只能反过来一本本查。
std::vector<std::string> all_books();

// 从书库里删一件东西。目录只删空的 —— 非空目录报 NotEmpty,由界面把话说清楚,
// 而不是默默把一整个子目录连带里面的书端掉。
enum class RemoveResult { Ok, NotEmpty, Failed };
RemoveResult remove_entry(const std::string &path);

// 改名。只换最后那一节名字,所以 new_name 里不许有斜杠 —— 改名不是挪位置。
enum class RenameResult { Ok, InvalidName, Exists, Missing, Failed };
// 书和目录都能改。改名之后这本书(目录的话是里面每一本书)的书签、划线、最近
// 在读的位置和阅读时长都要跟着认到新路径上 —— 那些一律按书路径存,不跟着走就等
// 于改一次名把攒下来的东西全丢了。
RenameResult rename_entry(const std::string &path, const std::string &new_name);

struct Recent {
    std::string path;
    std::string title;
    int chapter = 0;
    int char_offset = 0;
    int64_t opened = 0;  // epoch 秒
};

// 最近在读,新的在前。文件里已经不存在的那些会被剔掉。
std::vector<Recent> recents();
// 记一条,已有就把原来的位置更新并提到最前。
void touch(const std::string &path, const std::string &title, int chapter, int char_offset);
void forget(const std::string &path);

struct Bookmark {
    int chapter = 0;
    int char_offset = 0;
    std::string label;
    int64_t at = 0;  // epoch 秒
};

// 书签按书分文件存,插进书里的位置由章 + 字符偏移定,所以换字号也跳得回去。
std::vector<Bookmark> bookmarks(const std::string &book_path);
// 返回新书签的下标。同一页已经有书签就只更新标签,不重复插。
int add_bookmark(const std::string &book_path, int chapter, int char_offset,
                 const std::string &label);
bool remove_bookmark(const std::string &book_path, int index);
// 所有书加起来一共多少条书签。成就那边拿它当起点。
size_t count_all_bookmarks();

}  // namespace shelf
