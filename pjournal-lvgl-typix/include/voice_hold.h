#pragma once

#include <lvgl.h>

#include <string>

// 「按住空格说话」在 app 侧的那几步,七家共用的部分。
//
// 只有 app 知道此刻有没有聚焦的输入框、输入法是不是正在接管(各自的前置判断留在各自
// 的 app_ui_voice_hold_begin() 里),所以本文件不管那些;它只管按下去之后到松手之间
// 都要走的那几步:抹掉 tty 已经打进来的空格、开录、收结果插字。
//
// 放在这里而不是每个 app 各写一遍,是因为那几步里有两处很容易写错的地方:退格必须
// 只发生一次(键盘挂在多个 event 节点上,派发会来好几趟),以及「上一轮还在识别」时
// 不能开新的一轮。见下面各自的注释。
//
// 依赖 LVGL —— 只有 app 链它,typix-voice-agent 那边不碰。

// 空格长按成立。做了就返回 true;这一下不该接管(上一轮还没收尾)返回 false。
// 调它之前先判自家的前置条件(有没有输入框等),不满足就别调。
bool voice_hold_begin();

// 松手。没开始过就什么都不做(键盘多节点派发会把这一下叫好几次)。
void voice_hold_end();

// 把攒下的识别结果插到 target 处,target 为空则丢弃;错误文案写进 err。
// 返回 true 表示真的插了字 —— 插进 pjournal 编辑器那种「正文画在不透明叠加层上」的
// 输入框之后,调用方还得自己补一下重绘(见 app_ui.cpp 的 editor_refresh_after_change)。
bool voice_hold_poll(lv_obj_t *target, std::string &err);
