#pragma once

#include <lvgl.h>

#include <cstdint>
#include <string>
#include <vector>

// 「正在播放」面板那块封面。
//
// 原版是 72×72 灰度、只在面板右上角那 72 点里画;这边面板是彩色 1024×768,
// 所以按「屏幕能放下的最大正方块」(min(宽,高),见 ui_cover_size)解一张,
// 首页角落那块和按 f 的全屏那块都从这一张上出 —— 颜色保留。取图和解码都在
// 工作线程上(JPEG 走 tjpgd、PNG 走 lodepng,都是纯内存计算,不解出 LVGL 的
// 图片对象),结果回主线程再挂到界面上。
//
// 注意 PNG 那条路会临时向 LVGL 的内存池要一块 4 字节/像素的缓冲 —— 板子上这块
// 池子只有二十几 MB,所以 kMaxPixels 那道闸门既是省时间也是省内存。

// 取一次封面:按 Go 版的候选顺序 — 先问 CDN 要缩略图(?param=NyN),不成就退回
// 原图 —— 每个候选都要过「2xx + 4MB 以内 + 100 万像素以内」,然后把中心方裁、
// 缩到 side×side、统一成 LVGL 的 RGB888(即内存里的 B,G,R:两个解码器的原始
// 通道序不同 —— tjpgd 直接给 BGR,lodepng 给 RGBA,在这一步归一)。
// 网络失败、状态码不对、超限、解码失败都返回 false;调用方转去画占位图。
//
// 工作线程调用。成功时 pixels 里是 side*side*3 字节。
bool cover_fetch(const std::string &cover_url, int side, std::vector<uint8_t> &pixels);

// Go 版 defaultSongCover 那张「黑胶」占位图,按 side 放大。主线程调用。
// 返回的 dsc 直接喂 lv_image_set_src;side 变了会重新生成。
const lv_image_dsc_t *cover_placeholder(int side);

// 换歌时先清掉上一首的封面(界面立刻回到占位图),解码好了再塞进来。
// 两个都只在主线程调用。
void cover_clear();
void cover_set(std::vector<uint8_t> pixels, int side);

// 当前封面;还没就绪(或者压根没有 URL)返回 NULL。
const lv_image_dsc_t *cover_current();

// 「喜欢」那颗心,size×size,填 color。这颗心是程序化画出来的 —— 界面字体不一定
// 带 U+2665,而且就算带,不同字体的观感也没法控。RGB888 没有 alpha 通道,四个角
// 只能填成背景色,所以底色得调用方给进来(填错的话角上会露出一块方边)。
// 按 (size, color) 缓存,主线程调用。
const lv_image_dsc_t *cover_heart(int size, uint32_t color, uint32_t bg);
