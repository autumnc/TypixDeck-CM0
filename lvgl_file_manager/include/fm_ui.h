#pragma once

// 界面层对外的全部接口。main.cpp 只认这几个,linux_input.cpp 通过 5 个
// extern "C" 符号(app_ui_*)找到这里。
void fm_ui_create();

// 每个主循环周期调一次:驱动列表重建、视频取帧、时钟刷新。
void fm_ui_tick();

bool fm_ui_should_quit();

// 触摸:落在哪个控件上由界面层自己判断(见 main.cpp 的 touch_click_cb)。
void fm_ui_tap(int x, int y, void *obj);
