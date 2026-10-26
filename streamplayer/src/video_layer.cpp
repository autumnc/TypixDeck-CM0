#include "video_layer.h"

#include <algorithm>
#include <cmath>

namespace {

// 0xffRRGGBB → RGB565。R 取高 5 位、G 取高 6 位、B 取高 5 位,凑满 16 位。
inline uint16_t to565(uint32_t color) {
    return uint16_t(((color >> 8) & 0xF800) | ((color >> 5) & 0x07E0) | ((color >> 3) & 0x001F));
}

// 目标坐标 → 源像素索引。目标那一格的中心落在源图的哪个像素上,越界就夹住。
inline int32_t map_index(double position, double display_size, int source_size) {
    const double pixel = std::floor(position * source_size / display_size);
    if(pixel < 0) return 0;
    if(pixel >= source_size) return source_size - 1;
    return int32_t(pixel);
}

void set_dsc(lv_image_dsc_t &dsc, lv_color_format_t format, int width, int height, const void *data,
             size_t bytes) {
    const int bytes_per_pixel = format == LV_COLOR_FORMAT_RGB565 ? 2 : 4;
    dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    dsc.header.cf = format;
    dsc.header.flags = 0;
    dsc.header.w = uint16_t(width);
    dsc.header.h = uint16_t(height);
    dsc.header.stride = uint16_t(width * bytes_per_pixel);
    dsc.data_size = uint32_t(bytes);
    dsc.data = static_cast<const uint8_t *>(data);
    dsc.reserved = nullptr;
}

void prepare_image(lv_obj_t *image, bool clickable) {
    lv_obj_set_style_bg_opa(image, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(image, 0, 0);
    lv_obj_set_style_pad_all(image, 0, 0);
    lv_obj_set_style_radius(image, 0, 0);
    lv_obj_remove_flag(image, LV_OBJ_FLAG_SCROLLABLE);
    // 图像本身别去拉伸:对象尺寸就是图像尺寸,内部对齐按左上角原样贴。
    lv_image_set_inner_align(image, LV_IMAGE_ALIGN_TOP_LEFT);
    if(clickable) lv_obj_add_flag(image, LV_OBJ_FLAG_CLICKABLE);
    else lv_obj_remove_flag(image, LV_OBJ_FLAG_CLICKABLE);
}

}  // namespace

VideoLayer::~VideoLayer() {
    detach();
}

void VideoLayer::attach(lv_obj_t *parent) {
    if(video_ || !parent) return;
    lv_display_t *display = lv_obj_get_display(parent);
    screen_w_ = int(lv_display_get_horizontal_resolution(display));
    screen_h_ = int(lv_display_get_vertical_resolution(display));

    video_ = lv_image_create(parent);
    prepare_image(video_, true);
    lv_obj_add_flag(video_, LV_OBJ_FLAG_HIDDEN);

    // 字幕在视频上面,不吃点击 —— 点到字幕也该当成点到了画面。
    caption_ = lv_image_create(parent);
    prepare_image(caption_, false);
    lv_obj_add_flag(caption_, LV_OBJ_FLAG_HIDDEN);
}

void VideoLayer::detach() {
    if(video_) {
        lv_obj_delete(video_);
        video_ = nullptr;
    }
    if(caption_) {
        lv_obj_delete(caption_);
        caption_ = nullptr;
    }
    video_pixels_.clear();
    caption_pixels_.clear();
    xmap_.clear();
    ymap_.clear();
    video_dsc_ = lv_image_dsc_t {};
    caption_dsc_ = lv_image_dsc_t {};
    frame_w_ = frame_h_ = image_w_ = image_h_ = 0;
}

void VideoLayer::set_mode(bool width_fill) {
    if(width_fill_ == width_fill) return;
    width_fill_ = width_fill;
    if(frame_w_ > 0) place();
}

void VideoLayer::set_frame(const uint32_t *rgb, int w, int h, int aspect_n, int aspect_d) {
    if(!video_ || !rgb || w <= 0 || h <= 0) return;
    if(aspect_n <= 0 || aspect_d <= 0) {
        aspect_n = 1;
        aspect_d = 1;
    }
    if(w != frame_w_ || h != frame_h_ || aspect_n != aspect_n_ || aspect_d != aspect_d_) {
        frame_w_ = w;
        frame_h_ = h;
        aspect_n_ = aspect_n;
        aspect_d_ = aspect_d;
        place();
    }
    if(image_w_ <= 0 || image_h_ <= 0) return;

    for(int y = 0; y < image_h_; ++y) {
        const uint32_t *source = rgb + size_t(ymap_[size_t(y)]) * size_t(frame_w_);
        uint16_t *destination = video_pixels_.data() + size_t(y) * size_t(image_w_);
        for(int x = 0; x < image_w_; ++x) destination[x] = to565(source[xmap_[size_t(x)]]);
    }
    lv_obj_remove_flag(video_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_invalidate(video_);
}

void VideoLayer::set_caption(const uint32_t *argb, int w, int h) {
    if(!caption_) return;
    if(!argb || w <= 0 || h <= 0 || w > screen_w_ || h > screen_h_) {
        const bool was_visible = caption_w_ > 0;
        caption_w_ = caption_h_ = 0;
        caption_pixels_.clear();
        lv_obj_add_flag(caption_, LV_OBJ_FLAG_HIDDEN);
        if(was_visible) lv_obj_invalidate(lv_screen_active());
        return;
    }
    const bool resized = w != caption_w_ || h != caption_h_;
    caption_pixels_.assign(argb, argb + size_t(w) * size_t(h));
    caption_w_ = w;
    caption_h_ = h;
    set_dsc(caption_dsc_, LV_COLOR_FORMAT_ARGB8888, w, h, caption_pixels_.data(),
            caption_pixels_.size() * sizeof(uint32_t));
    lv_image_set_src(caption_, &caption_dsc_);
    lv_obj_set_size(caption_, w, h);
    place_caption();
    lv_obj_remove_flag(caption_, LV_OBJ_FLAG_HIDDEN);
    // 尺寸变了就得整屏擦一次:旧的那块比新的大,只失效新矩形会留下边。
    if(resized) lv_obj_invalidate(lv_screen_active());
    else lv_obj_invalidate(caption_);
}

void VideoLayer::set_caption_inset(int inset) {
    const int clamped = std::max(0, inset);
    if(clamped == caption_inset_) return;
    caption_inset_ = clamped;
    if(caption_w_ > 0) {
        place_caption();
        lv_obj_invalidate(lv_screen_active());
    }
}

void VideoLayer::clear() {
    hide();
    lv_obj_invalidate(lv_screen_active());
}

void VideoLayer::hide() {
    if(video_) lv_obj_add_flag(video_, LV_OBJ_FLAG_HIDDEN);
    if(caption_) lv_obj_add_flag(caption_, LV_OBJ_FLAG_HIDDEN);
}

void VideoLayer::place() {
    if(!video_) return;
    if(frame_w_ <= 0 || frame_h_ <= 0 || screen_w_ <= 0 || screen_h_ <= 0) {
        image_w_ = image_h_ = 0;
        lv_obj_add_flag(video_, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    const double ratio = double(aspect_n_) / double(aspect_d_);
    double scale = double(screen_w_) / (double(frame_w_) * ratio);
    if(!width_fill_) scale = std::min(scale, double(screen_h_) / double(frame_h_));
    const double display_w = double(frame_w_) * ratio * scale;
    const double display_h = double(frame_h_) * scale;
    const double left = (double(screen_w_) - display_w) / 2.0;
    const double top = (double(screen_h_) - display_h) / 2.0;

    // 只留落在屏内那部分:比屏还高的画面就在这儿裁掉。顺带把缓冲上限定在屏大小以内
    // —— 否则一路竖屏片源能要到几 MB。
    const int x0 = std::max(0, int(std::lround(left)));
    const int y0 = std::max(0, int(std::lround(top)));
    const int x1 = int(std::min<int64_t>(screen_w_, std::llround(left + display_w)));
    const int y1 = int(std::min<int64_t>(screen_h_, std::llround(top + display_h)));
    image_w_ = std::max(0, x1 - x0);
    image_h_ = std::max(0, y1 - y0);
    x_ = x0;
    y_ = y0;
    if(image_w_ <= 0 || image_h_ <= 0) {
        lv_obj_add_flag(video_, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    xmap_.resize(size_t(image_w_));
    ymap_.resize(size_t(image_h_));
    for(int i = 0; i < image_w_; ++i)
        xmap_[size_t(i)] = map_index(double(i + x0) + 0.5 - left, display_w, frame_w_);
    for(int i = 0; i < image_h_; ++i)
        ymap_[size_t(i)] = map_index(double(i + y0) + 0.5 - top, display_h, frame_h_);

    video_pixels_.assign(size_t(image_w_) * size_t(image_h_), 0);
    set_dsc(video_dsc_, LV_COLOR_FORMAT_RGB565, image_w_, image_h_, video_pixels_.data(),
            video_pixels_.size() * sizeof(uint16_t));
    lv_image_set_src(video_, &video_dsc_);
    lv_obj_set_pos(video_, x_, y_);
    lv_obj_set_size(video_, image_w_, image_h_);
    // 摆位或尺寸变了:旧矩形可能比新的大,整屏擦一次最省心(只在换流/换模式时发生)。
    lv_obj_invalidate(lv_screen_active());
}

void VideoLayer::place_caption() {
    if(!caption_ || caption_w_ <= 0 || caption_h_ <= 0) return;
    int cx = (screen_w_ - caption_w_) / 2;
    int cy = screen_h_ - caption_inset_ - 14 - caption_h_;
    if(cx < 0) cx = 0;
    if(cx + caption_w_ > screen_w_) cx = std::max(0, screen_w_ - caption_w_);
    if(cy + caption_h_ > screen_h_) cy = std::max(0, screen_h_ - caption_h_);
    if(cy < 0) cy = 0;
    lv_obj_set_pos(caption_, cx, cy);
}
