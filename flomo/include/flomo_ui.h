#pragma once

#include <lvgl.h>

// Flomo 笔记的整个界面层,以及 linux_input.cpp 要的那 5 个 extern "C" 入口。
//
// 界面尺寸的基准字号是 40(和设备的 font_size 一致),纵向写死的像素一律过 ui_px()
// 换算,字号改了框架不会把字切掉 —— 这条是 pjournal/Launcher 反复强调的规矩。

void flomo_ui_create();
void flomo_ui_tick();
bool flomo_ui_should_quit();

// 触摸:pointer indev 的 CLICKED 事件转发进来,obj 是被点中的那个控件(可能为空)。
// 列表卡片上挂了动作,点一下就进详情;没挂动作的地方按坐标兜底。
void flomo_ui_tap(int x, int y, lv_obj_t *obj);
