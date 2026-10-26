#pragma once
#include <string>

// 转码档位。**与上游不同**:上游靠服务端二次转码在 Width/Fit 之间热切换,本机在
// 4:3 屏上改成「服务端给一个够大的源 + 本地缩放」,所以这里只描述请求尺寸,不再随
// 模式变化。width_fill 只影响 video_layer 的缩放策略(裁边 / 留黑边)。
struct StreamOptions {
    bool width_fill = true;
    int subtitle = -1;
    // 请求服务端把画面缩进 1024x768 的盒子(保持原比例):16:9 → 1024x576,
    // 4:3 → 1024x768,2.35:1 → 1024x436。本地再按模式裁/缩到最终显示矩形。
    int max_width() const { return 1024; }
    int max_height() const { return 768; }
    bool operator==(const StreamOptions &o) const {
        return width_fill == o.width_fill && subtitle == o.subtitle;
    }
    bool operator!=(const StreamOptions &o) const { return !(*this == o); }
};

struct SubtitleTrack {
    int index = -1;
    std::string title, codec;
};
