#pragma once

#include <string>

// 界面层。整个界面每帧整片重建,点击落在哪个控件上由这里自己维护的命中表判断
// (和 reader 的 ui_kit 同一套做法):控件不挂回调,免得对象删了回调悬空。
//
// 对外只有下面这几个入口 —— pjournal 的 linux_input.cpp 要的那 5 个 extern "C"
// 符号也在这里定义(见 ui.cpp 末尾),所以这个头不暴露它们。

void ui_create();                 // 建根界面、载字体
void ui_tick();                   // 每圈调:发现状态变了就重画
void ui_reload_font();            // 主题/字号变了
void ui_tap(int x, int y);        // 触摸点按
bool ui_should_quit();
bool ui_key(int key);             // 处理一个键;返回是否吃下了

// 载入随字号缩放:所有间距/高度都过 ui_px(),别写死像素 ——
// 界面字号调到 54 时写死的高度会被正文盖住(见 pjournal-lvgl-ui-scaling-rule)。
int ui_px(int base);
