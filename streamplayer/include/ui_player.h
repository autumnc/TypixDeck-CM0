#pragma once
#include "emby_client.h"
#include "player.h"

#include <lvgl.h>

#include <string>

// 播放视图:画面(VideoLayer)+ 控制条 + 字幕面板。自己管 Player/字幕,上层只管开关。
namespace ui_player {

// 这一次播放的来源。
//  - Emby:带上 client 与 playback(跳转要重新取一路流、进度要上报、字幕按窗口拉);
//  - 本地文件 / SMB 挂载:只有 source,字幕是同目录同名的 .srt/.vtt 转出来的 VTT 正文。
struct Request {
    PlaybackSource source;
    std::string title;
    bool width_fill = true;
    MediaClient *client = nullptr;  // Emby 才有
    Playback playback;              // 同上
    std::string subtitle_text;      // 本地字幕(VTT 正文);空 = 没有
};

// 建视图并起播。parent 一般是当前屏。重复调用会先把上一次收干净。
void open(lv_obj_t *parent, Request request);
// 停播 + 拆视图。finished() 之后由上层调用。
void close();
bool active();

// 主循环每次调一次。
void tick();
// 返回 true = 这个键播放视图吃掉了。
bool handle_key(int key);
void tap(int x, int y, lv_obj_t *obj);

// 该回浏览视图了:自然放完,或者用户按了 ✕。视图本身还在,等上层 close()。
bool finished();

}  // namespace ui_player
