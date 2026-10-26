#pragma once

#include <lvgl.h>

// 阅读页这一屏:canvas 之上的那些东西 —— 顶部状态栏,以及回车叫出来的菜单(目录、
// 进度、书签、设置)。
//
// 正文本身不在这里画,归 reader_page(canvas 挂在 root 上,长生命周期)。这一层
// 每帧重建,盖在 canvas 上面。
namespace ui_reader {

// 画状态栏和当前浮层。canvas 得先由调用方 render 过。
void draw(lv_obj_t *layer);
// 吃键。返回 true 表示这一下归阅读页处理(含浮层)。
bool key(int key);
// 有浮层开着的时候 Esc 是「关浮层」,不该直接退回书架。
bool busy();

// 长按 → 开始选字。收下了返回 true(见 app.h);正文以外、浮层开着的时候不收。
bool long_press(int x, int y);
// 拖动 → 滚注文卡片。卡片没开着就不收(返回 false),那一下留给别的屏去分辨。
bool drag(int dy);
// 选字拖动:手指挪到哪儿,选区另一头跟到哪儿。
void select_move(int x, int y);
// 松手:选区定下,弹菜单问要拿它干什么。
void select_end();

}  // namespace ui_reader
