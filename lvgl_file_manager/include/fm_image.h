#pragma once

#include <cstdint>
#include <string>
#include <vector>

// 解好的位图:RGB565,行内紧凑排列(stride = w 个 uint16)。
//
// 不用 lv_image_decoder 那条路:LVGL 的 FILE 源要先过 lv_fs 打开文件,而本工程
// 的 lv_conf.h 是四个工程共用的一份,里头没开任何 fs 驱动;为一个查看器去改全局
// 配置不划算。改成自己解、自己给 LVGL 一个 lv_image_dsc_t(LV_IMAGE_SRC_VARIABLE),
// 内置的 bin_decoder 会直接拿这块内存当已解码数据用,效果一样,还省掉一层。
struct FmImage {
    int w = 0;
    int h = 0;
    std::vector<uint16_t> px;  // RGB565

    bool ok() const { return w > 0 && h > 0 && px.size() >= (size_t)w * h; }
    void reset() {
        w = 0;
        h = 0;
        px.clear();
    }
};

// 解一张图。超过 max_w/max_h 的图会按整数倍盒式降采样,结果保证两个方向都不超过
// max_w/max_h 的 1.5 倍 —— 省内存,也省掉 LVGL 每帧对大图的采样。
//
// jpg / png / gif / bmp 走静态链进来的系统库;其余(webp / tiff / avif …)交给
// ffmpeg 子进程。失败返回 false 并填 err(中文,直接拿去显示)。
bool fm_image_load(const std::string &path, FmImage &out, int max_w, int max_h,
                   std::string &err);
