#pragma once
#include <lvgl.h>

// 界面层对 main.cpp 的全部接口。main.cpp 只管 LVGL/fb0/输入接线/启动器交接,视图状态
// 与路由都留在这里(app.cpp)。
void app_create();
void app_tick();
bool app_should_quit();
void app_request_quit();
void app_handle_key(int key);                 // linux_input 解出来的键(AppKey 或 ASCII)
void app_tap(int x, int y, lv_obj_t *obj);    // 触摸点击:obj 是被点中的控件,可能为空

// 当前是不是「最外层」(浏览页)。Ctrl+Q 只有在最外层才退得出去。
bool app_is_main_screen();

// 共用层字体(走 pjournal 的 font_manager,带 CJK 回退链)。界面各视图都用它。
const lv_font_t *app_font();
