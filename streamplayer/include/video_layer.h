#pragma once
#include <cstdint>
#include <lvgl.h>
#include <vector>

// 视频层:把 Y4mReader 交出来的 0xffRRGGBB 帧按模式缩放成 RGB565 写进一块 lv_image 的
// 缓冲;字幕是另一块 ARGB8888 的 lv_image 叠在上面(alpha 混色交给 LVGL)。
//
// **有意偏离**:上游是「自有 fb 双页 PAN 合成」——自己把视频、界面、字幕合成到一块内存再
// 整屏翻页。这里视频和字幕只是两个 lv_image,控制条是普通 LVGL 控件,层级由 LVGL 保证。
// 好处是每帧只重画视频那一个矩形,黑边和控件不跟着重绘。
//
// 字幕用 LVGL 自己混色走的是 lv_color_24_16_mix(c1, c2, mix):c1 是**非预乘**的直通
// RGB,alpha 单独传。所以 subtitles::Image 的 ARGB 可以原样交进来,不用先预乘。
class VideoLayer {
public:
    VideoLayer() = default;
    ~VideoLayer();
    VideoLayer(const VideoLayer &) = delete;
    VideoLayer &operator=(const VideoLayer &) = delete;

    // 挂到 parent(一般是当前屏)。两块 lv_image 都建好、先藏着,等第一帧再显。
    void attach(lv_obj_t *parent);
    void detach();

    // true:按宽度铺满(16:9 片源在 4:3 屏上上下各留 96 黑边);比屏还高的画面上下裁掉。
    // false:整幅装进屏里,四周留黑边。
    void set_mode(bool width_fill);
    bool mode() const { return width_fill_; }

    // 一帧。w/h 是解码尺寸,aspect_n:aspect_d 是像素宽高比(ffmpeg 的 A 标签)。
    void set_frame(const uint32_t *rgb, int w, int h, int aspect_n, int aspect_d);
    // 字幕位图(ARGB,0 = 透明)。空指针或 0 尺寸 = 收起来。
    void set_caption(const uint32_t *argb, int w, int h);
    // 控制条可见时字幕往上抬,别被压住。inset 是控制条高度,0 = 贴着屏底。
    void set_caption_inset(int inset);

    // 收掉画面(停止/回浏览页)。黑边还留着,调用方看着办。
    void clear();

    int x() const { return x_; }              // 显示矩形在屏上的位置
    int y() const { return y_; }
    int width() const { return image_w_; }    // 显示矩形尺寸(不是解码尺寸)
    int height() const { return image_h_; }
    int screen_width() const { return screen_w_; }
    int screen_height() const { return screen_h_; }

private:
    void place();          // 重算 LUT / 摆位 / 重建缓冲
    void place_caption();  // 字幕按屏幕居中、贴底(控制条可见时抬到它上面)
    void hide();

    lv_obj_t *video_ = nullptr;
    lv_obj_t *caption_ = nullptr;
    lv_image_dsc_t video_dsc_{};
    lv_image_dsc_t caption_dsc_{};
    std::vector<uint16_t> video_pixels_;
    std::vector<uint32_t> caption_pixels_;

    // 目标像素 → 源像素的行列。上游也是查表:60 万像素的循环里做除法受不了。
    std::vector<int32_t> xmap_, ymap_;

    int screen_w_ = 0, screen_h_ = 0;
    int frame_w_ = 0, frame_h_ = 0, aspect_n_ = 1, aspect_d_ = 1;
    int image_w_ = 0, image_h_ = 0, x_ = 0, y_ = 0;
    int caption_w_ = 0, caption_h_ = 0, caption_inset_ = 0;
    bool width_fill_ = true;
};
