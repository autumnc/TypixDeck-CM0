#pragma once

#include "models.h"

#include <string>
#include <vector>

// 支持的本地音频后缀(小写比较)。
bool is_supported_music_file(const std::string &name);

// `<path>.name` 里那行标题(原版存的 sidecar),没有就退回文件名去后缀。
std::string local_song_title(const std::string &path, const std::string &fallback);

// 递归扫 root,把 .mp3/.flac 收成歌单。排序按小写路径排 —— 同一张专辑的文件自然
// 聚在一起。root 不存在不算错,返回空表。
std::vector<Song> scan_local_music(const std::string &root);

// 把下载目录里所有音频和残留的 .netease-*.tmp 删掉,返回删掉的文件数。
int clear_download_cache(const std::string &directory);

// 文件名里不能出现的字符换成下划线,超长按字符截断。下载目标路径靠它保证可写。
std::string safe_file_name(const std::string &text);

// 下载落盘位置:`<目录>/<专辑>/<歌手 - 歌名>.mp3`。专辑名空的话进「未知专辑」。
std::string download_target_path(const std::string &directory, const Song &song);
