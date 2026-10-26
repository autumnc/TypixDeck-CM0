#pragma once

#include <lvgl.h>

// 「书架」这一屏:最近在读 + 当前目录的文件浏览器,合成一张可滚动的列表。
//
// 列表内容靠 reload() 重建 —— 目录可能被别的程序改过(拷了本书进去),所以进这
// 一屏、读完一本书回来都要重扫一遍,不能只在启动时扫一次。
namespace ui_shelf {

// 重扫当前目录和最近在读。进屏、目录变化、退出阅读页时调。
void reload();
// 回到书库根目录(设置里改了书库目录之后调)。
void reset_to_root();

void draw(lv_obj_t *layer);
// 吃键。上下移动/回车打开/Backspace 上一级/m 在光标那本书上开管理菜单(打开、删除、
// 查看信息)。左右留给切 tab,不在这里吃。
bool key(int key);

}  // namespace ui_shelf
