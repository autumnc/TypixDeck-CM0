#pragma once

#include <cstdint>
#include <ctime>
#include <string>
#include <vector>

// 目录项。name 是 basename(不带路径),path 由调用方用 fm_join() 拼。
struct FsEntry {
    std::string name;
    bool is_dir = false;
    bool is_hidden = false;
    bool is_symlink = false;
    uint64_t size = 0;
    time_t mtime = 0;
};

enum class FmKind { Dir, Text, Image, Video, Other };

// 这个文件打开后该走哪条渲染路。只看扩展名,不看内容 —— 内容判定留给各自的
// 后端(图片按魔数,视频丢给 ffmpeg)。
FmKind fm_kind_of(const std::string &path);

// 列目录并排序:目录在前,然后按名字(大小写不敏感、按字节序,对纯 ASCII 就是
// 字典序;中文按 UTF-8 字节序,够用且稳定)。list_dir 失败返回 false 并填 err。
bool fm_list_dir(const std::string &path, std::vector<FsEntry> &out, bool show_hidden,
                 std::string &err);

std::string fm_join(const std::string &dir, const std::string &name);
// "/a/b" -> "/a";"/a" -> "/";"/" -> "/"。用于「上级目录」。
std::string fm_parent(const std::string &path);
std::string fm_basename(const std::string &path);
// 规范化成绝对路径(剥 ./ ../ 和重复斜杠),不解析符号链接。失败返回原串。
std::string fm_normalize(const std::string &path);
std::string fm_home();

// 小写、不含点。没有扩展名返回空串。".bashrc" 这种点开头的返回空串(它不是扩展名)。
std::string fm_extension(const std::string &name);

bool fm_is_dir(const std::string &path);
bool fm_exists(const std::string &path);

// 人类可读的大小 / 时间,给列表右列和状态栏用。
std::string fm_human_size(uint64_t bytes);
std::string fm_format_time(time_t t, const char *fmt);

// 建/改/删。失败返回 false 并把原因写进 err(中文,直接拿去显示)。
bool fm_create_dir(const std::string &path, std::string &err);
bool fm_create_file(const std::string &path, std::string &err);
bool fm_rename(const std::string &from, const std::string &to, std::string &err);
// 目录递归删。调用方的确认框是最后一道闸,这里只做安全检查(拒绝 "/" 和空路径)。
bool fm_remove(const std::string &path, std::string &err);

// 名字里不能有 '/' 和 NUL,且不能是 "." / "..",也不能为空。用于所有「新建/重命名」
// 的输入校验 —— 非法名直接挡在文件系统调用之前。
bool fm_valid_name(const std::string &name);
