#pragma once

#include <lvgl.h>

#include <functional>
#include <string>

// 底部那条单行内联编辑器。划线笔记和书架改名共用 —— 两边都是「打一行字,回车收下」,
// 差别只在提示语和收下之后干什么。
//
// 状态全在 C++ 变量里、每帧重画:内容层(g_layer)是每帧现删现建的,挂上去的
// lv_textarea 活不过一帧,所以这里照本工程的规矩自己画文字和光标。
//
// 打开期间是模态的:key() 连认不出来的键也一并吃掉 —— 不然方向键会漏到下面把
// 正文翻页,边写笔记边跑页。
namespace ui_edit {

// 起一次输入法。开机调一次就够;连不上(没有 session bus、fcitx5 没跑)会自己降级
// 成「没有输入法」,编辑器只剩打字和退格。
void init();

// 打开。hint 是还没打字时显示的灰字,initial 是带出来的原文。done(ok, text) 在
// 收下时回调:回车 ok=true,Esc ok=false。编辑器先把摊收了再回调,所以回调里可以
// 直接再开一个。
void open(const std::string &hint, const std::string &initial,
          std::function<void(bool, const std::string &)> done);

bool active();

// 不回调直接收摊。关书、换屏这类编辑器已经没意义的场合用。
void close();

// 画在最后 —— 它得盖在别的界面之上。
void draw(lv_obj_t *layer);

// 吃键。编辑器开着的时候一律返回 true。
bool key(int key);

}  // namespace ui_edit
