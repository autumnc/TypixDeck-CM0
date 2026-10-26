#pragma once
#include "ui_player.h"

#include <lvgl.h>

#include <string>

// 浏览栈:源选择 →(Emby)Setup / Libraries / Items / Detail。它自己不起播放视图 ——
// 用户点了播放就把请求挂起来,由 app 取走再去开 ui_player(和 ui_player 之间不互相认)。
namespace ui_browse {

// 建视图。parent 一般是当前屏。重复调用会先把上一次收干净。
void open(lv_obj_t *parent);
void close();
bool active();

// 主循环每次调一次(收异步请求的回应)。
void tick();

// 返回 true = 这个键浏览栈吃掉了。
bool handle_key(int key);
void tap(int x, int y, lv_obj_t *obj);

// 长按空格听写:有输入框聚焦时才归它。app_ui_voice_hold_begin() 先问这一句。
bool voice_ready();

// 在源选择页 = app 的最外层(Ctrl+Q 只有这时候才退得出去)。
bool at_root();

// 用户点了播放:取走一次请求(取走后返回 true),app 拿去开 ui_player。
bool take_play(ui_player::Request *out);
// 播放视图关掉之后回来:按当前状态把视图重建一遍。
void resume();

// STREAMPLAYER_PLAY 自证入口:递一个本地播放请求,下一帧被 take_play 取走。
void play_local(const std::string &path, const std::string &title, const std::string &subtitle_text);

}  // namespace ui_browse
