#pragma once

#include <lvgl.h>

// AI 聊天的整个界面层,外加 linux_input.cpp 要的那 5 个 extern "C" 入口。
//
// 主题和字号不另存一份:直接读启动器那套(主题/界面字号在共享设置
// ~/.pjournal-lvgl/settings/,界面字体在 ~/.typix-launcher/ui_font_file),
// 启动器里改完这里跟着变。
//
// 纵向写死的像素一律过 ui_px() 换算(基准 27,和 Launcher 同一套),
// 能跟着行高走的就别写死。

void chat_ui_create();
void chat_ui_tick();
bool chat_ui_should_quit();

// 触摸:pointer indev 的 CLICKED 转发进来,obj 是被点中的那个控件(可能为空)。
void chat_ui_tap(int x, int y, lv_obj_t *obj);
