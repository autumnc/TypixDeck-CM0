#pragma once

#include <lvgl.h>

// 「设置」这一屏:正文字体、字号、行距、页边距、对齐、主题、状态栏开关。
//
// 同一组设置有两个入口 —— 底部 tab 里是整屏,阅读页的菜单里是半屏浮层。两边的
// 行和键位完全一样,只有面板几何不同,所以是两个 draw、一套 key。
namespace ui_settings {

void draw(lv_obj_t *layer);
// 阅读页菜单里开出来的浮层。
void draw_overlay(lv_obj_t *layer);
bool overlay_open();
void open_overlay();
void close_overlay();

// 吃键。两种模式共用。返回 true 表示吃掉了。
bool key(int key);

}  // namespace ui_settings
