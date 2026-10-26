#pragma once

struct lv_obj_t;

void app_ui_create();
void app_ui_reload_theme();
void app_ui_reload_font();
bool app_ui_should_quit();
void app_ui_tick();
// 触摸屏点击的入口:由 pointer indev 的事件回调转发进来。x/y 是屏幕像素,obj 是点中的
// 控件(动作就挂在它身上),点空白处则为 nullptr。
void app_ui_tap(int x, int y, struct lv_obj_t *obj);
