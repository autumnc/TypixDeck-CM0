#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct TextDoc {
    bool ok = false;
    std::string error;
    // 识别出来的源编码,显示在状态栏(BOM 会单独标出来)。
    std::string encoding;
    // 文件比 MAX_BYTES 大,只读了前面一段 —— 界面要提示,免得用户以为文件就这么点。
    bool truncated = false;
    uint64_t file_size = 0;
    // 已转成 UTF-8 的行,不含换行符。制表符已展开成空格(列宽固定 4)。
    std::vector<std::string> lines;
};

// 读一个文本文件并做编码判定。默认最多读 8MB —— 这是查看器不是编辑器,再大的文件
// 整份读进来对 400MB 内存的设备不划算,截断后界面会提示。
bool fm_text_load(const std::string &path, TextDoc &out, size_t max_bytes = 8u * 1024 * 1024);
