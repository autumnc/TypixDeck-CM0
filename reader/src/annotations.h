#pragma once

#include <cstdint>
#include <string>
#include <vector>

// 划线笔记:在正文里选中一段字,给它涂一层底色,愿意的话再写一句话。
//
// 位置和书签一样按「章 + 章内字符偏移」记,不记页码 —— 换个字号重排之后字符偏移
// 还对得上,页码全变了。存的时候顺带把选中的那段原文抄一份(snippet):列表里要
// 直接显示它,不能指望重排之后再回正文里去取那一段。
namespace annotations {

struct Mark {
    int chapter = 0;
    int char_start = 0;
    int char_len = 0;  // 选中的字数
    int64_t at = 0;    // 记下的时间(unix 秒)
    std::string note;  // 笔记。空的也算一条 —— 只划线不写话是常事
    std::string snippet;
};

// 一本书的全部划线,按记下的先后排。
std::vector<Mark> list(const std::string &book_path);

// 记一条。同一段(同章、同起点)再记一次只是把长度、原文和笔记改掉。
// 返回它在这本书表里的下标;给不了(路径空)返回 -1。
int add(const std::string &book_path, int chapter, int char_start, int char_len,
        const std::string &snippet, const std::string &note);

// 改某一条的笔记(划完再回头补写)。index 越界返回 false。
bool set_note(const std::string &book_path, int index, const std::string &note);

bool remove(const std::string &book_path, int index);

// 书在书架上改了名:把它那份划线认到新路径的名字下。文件按路径的哈希取名,不搬
// 就等于改名之后这本书的划线全丢了。本来就没有划线文件时算成功。
bool move_book(const std::string &old_path, const std::string &new_path);

}  // namespace annotations
