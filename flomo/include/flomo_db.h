#pragma once

#include "flomo_model.h"

#include <string>

// 本地库放哪儿:~/.flomo-typix/memos.json。和 pjournal 的设置目录分开,免得把
// 笔记数据和别人的配置混在一起。
std::string flomo_db_dir();

// memos.json 的读写。JSON 结构照搬原 C1ancher/Flomo 的 db.cpp,老库文件可以直接用。
bool flomo_db_load(Store &store);
bool flomo_db_save(const Store &store);
