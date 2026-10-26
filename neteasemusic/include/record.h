#pragma once

#include <lvgl.h>

#include <cstdint>
#include <vector>

// 首页正中那台「唱片机」。
//
// 为什么自己拼像素、不用 LVGL 的图片旋转:LVGL 的 rotate 是每帧现开一块临时缓冲
// 整图重采样(见 lv_draw_sw_transform.c),一帧几 MB 的 malloc/free,在这块板子上
// 又慢又不好估。这里改成一块常驻的 RGB888、每帧原地重画 —— 底色/唱盘/纹路/弧光
// 这些不动的东西只算一次、烘成一张静态底图,每帧只重画会动的两样:转着的封面圆片
// 和唱臂。LVGL 对 RAM 里的 variable 图是「直接拿指针用、不进图片缓存」的
// (lv_bin_decoder.c 里那条 use_directly),所以原地改完再 lv_obj_invalidate 就生效。
//
// 画布尺寸由 record_layout 定:按内容比例等比缩进给定的框、整体居中。角度和半径
// 一律用「唱盘半径 = 1」的归一化坐标算,只有落笔那一步才乘 R —— 换个屏幕尺寸
// 不用重调任何一个数。

// 主题变了调一次:底色用主题的 bg(唱盘就落在那块底色上),针尖用主题的 accent。
// 盘面和金属件是固定的一套深色材质,不跟主题 —— 见 record.cpp 顶上那段注释。
// 画布已经建好就当场重烘,不然等下一次 record_layout。
void record_set_palette(uint32_t bg, uint32_t accent);

// 把画布摆到屏幕上的 (x,y,w,h) 里。画布会等比缩到框内再居中,实际用的是多大
// 问 record_image_w/h。同一尺寸重复调用是廉价的(底图不重建)。
void record_layout(int x, int y, int w, int h);

// 当前画布。没 layout 过(或框太小)返回 NULL。
const lv_image_dsc_t *record_image();
int record_image_x();
int record_image_y();
int record_image_w();
int record_image_h();

// 塞一张 side×side 的封面进来,内存序是 B,G,R —— 和 cover.cpp 解出来给的那份
// 一致。收起时会按唱盘中那个圆的直径缩好缓存,之后每帧只做一次带旋转的双线性
// 采样。主线程调用。换歌时先 clear 再 set,中间那几帧就画默认盘心。
void record_set_cover(const std::vector<uint8_t> &rgb, int side);
void record_clear_cover();
bool record_has_cover();

// 唱臂的三个落位。播放时针尖压在盘面上;暂停时抬出盘沿一点(不收回歇位 —— 收回去
// 就和「停止」分不出来了);没在播就收回歇位。
enum class ArmPose { Rest, Cue, Play };

// 推一帧。pose 是唱臂要荡到的位姿,唱盘只在 Play 时转。返回 true 表示内容真的
// 变了、调用方得让那张图失效重绘。now_ms 走 app_now_ms() 那套单调时钟。
bool record_advance(uint32_t now_ms, ArmPose pose);
