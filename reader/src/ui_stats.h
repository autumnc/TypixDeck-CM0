#pragma once

#include <lvgl.h>

// 「统计」这一屏。四个子页签(概览 / 热力图 / 画像 / 成就)加上单本书的按天调整,
// 数据全部来自 stats_store 和 achievements。
//
// 子页签用 Tab 切换,四个子页都在同一个 tab 下 —— 左右键留给上层切主 tab,
// 翻页键在子页里各管各的。
namespace ui_stats {

// 数据可能变过(读完一本书回来、刚调过时长)时重算列表。进这一屏时调。
void reload();

void draw(lv_obj_t *layer);
// 吃键。没吃掉的返回 false。
bool key(int key);
// 触屏拖动往哪滚:热力图和画像是整页内容往下排的(一屏放不下),滚像素;概览 /
// 单本 / 成就是列表,滚行。
void drag(int dy);

}  // namespace ui_stats
