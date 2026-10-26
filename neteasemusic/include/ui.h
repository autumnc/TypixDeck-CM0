#pragma once

#include <lvgl.h>

#include "state.h"

// 整片重建当前视图。app.cpp 只在状态真的变了时调它。
void ui_render(const AppState &state);

// 启动时调一次:建屏幕底色、把输入法要用的像素宽度函数接上。
void ui_init();

// 主题换过之后调一次(设置页里切主题、或启动时 ui_init 里那次):按新主题重算配色、
// 把唱盘换到对应的那档材质。界面本身等下一次 ui_render 整片重建。
void ui_theme_reload();

// 点到了坐标 (x,y) 上的 obj(可能为 NULL)。返回 true 表示这次点击已经被处理。
bool ui_handle_tap(int x, int y, lv_obj_t *obj);

// 封面取图/解码的边长 = 屏幕能放下的最大正方块(min(宽,高))。全屏封面视图就是
// 按它 1:1 画的,首页那台唱片机从同一张图上采样出盘心那块圆片。cover 的取图/
// 解码要按这个尺寸来,所以 app.cpp 也得问一声,不能只让 ui.cpp 自己知道。
int ui_cover_size();

// 每 tick 推一帧唱片机动画。播放时盘在转、唱针落在盘上;暂停时盘停、针还在盘上;
// 没在放时针抬到盘外。不在首页时是空转(那块图根本不存在)。
// 内容真的变了才让那张图失效重绘,不触发整片重建。
void ui_record_tick(bool playing, bool paused);

// 小智语音浮层。没在重画的那几帧调 ui_voice_tick()(内部 150ms 节流,自己读状态
// 文件);ui_render 画完会自己把浮层抬回来,外面不用管。ui_voice_key 是 Esc 收起,
// 返回 true 表示这个键被吃掉了。
void ui_voice_tick();
bool ui_voice_key(int key);
