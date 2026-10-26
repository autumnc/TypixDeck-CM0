#pragma once

#include <lvgl.h>

// 界面层。main.cpp 只碰这几个:建界面、跑一拍、问要不要退出。
//
// 和启动器不同,GTD 是叶子 app:没有 exec 链,退出就是进程结束,回到 runsv 那层
// 再拉起启动器(见 KEY_BACK_TO_LAUNCHER / Ctrl+Q)。
void gtd_ui_create();
void gtd_ui_tick();
bool gtd_ui_should_quit();

// 触摸点击(pointer indev 上挂的唯一一个回调送进来的)。坐标 + 被点中的控件:
// 控件上挂了动作的(列表行、格子)直接跑,正文那种按坐标算。
void gtd_ui_tap(int x, int y, lv_obj_t *obj);
