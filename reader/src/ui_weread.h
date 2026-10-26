#pragma once

#include <lvgl.h>

// 微信读书那一屏。数据全从 weread_service 的快照里读,这里只做展示与输入 ——
// 联网、下载、排版都在 worker 上,界面每帧重建不碰任何阻塞操作。
namespace ui_weread {

// 切到这一屏时调一次:没数据就把本地书架读进来,顺便问问后台有没有要跳转的位置。
void enter();

void draw(lv_obj_t *layer);
// 吃一个键。返回 true 表示这个键被用掉了。
bool key(int key);
void drag(int dy);

}  // namespace ui_weread
