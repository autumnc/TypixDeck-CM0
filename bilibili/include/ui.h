#pragma once

// 界面层。控件是常驻的(retained mode),和 weather/GTD 那种每帧整片重建不一样 ——
// 这里要显示封面和逐帧刷新的视频画面,每帧重建太贵。结构变了(页、卡片、详情、
// 二维码)才整片重建,播放位置这类每帧都动的东西只由 ui_tick 做增量更新。
//
// linux_input.cpp 要的 5 个 app_ui_* 符号也在 ui.cpp 末尾定义,这个头不暴露它们。

void ui_create();        // 建根界面、载字体
void ui_tick();          // 每圈调:结构变了整片重建,否则只刷新动态部分
void ui_reload_font();   // 主题 / 字号变了
bool ui_should_quit();
bool ui_key(int key);    // 处理一个键;返回是否吃下了
