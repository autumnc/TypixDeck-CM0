#pragma once

#include <lvgl.h>

// fcitx5+rime 的候选条。只在搜索框上有意义:贴在搜索框下沿,放不下就翻到上沿。
//
// 界面每帧整片重建,所以这里不长期持有对象 —— 每次都拿当前屏幕当父对象,
// 根对象换了(重建过)就把候选条一并重建。没有输入法、或没在组字时整个隐藏。

// 候选条字号跟着 settings 里的输入法字号走。界面重建/字号变了以后要重设。
void ime_bar_set_font(lv_font_t *font);

// 界面把根对象 clean 掉之后必须调一次:候选条是根对象的子对象,已经被连带删了,
// 这里丢的是那几个悬空的静态指针。不调的话下一次 refresh 会去解引用已释放的对象。
void ime_bar_reset();

// 每帧调一次:ta 为聚焦中的搜索框(不聚焦传 nullptr)。
void ime_bar_refresh(lv_obj_t *ta);
