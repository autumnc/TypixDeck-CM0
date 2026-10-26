#pragma once

#include <lvgl.h>

#include <cstdint>
#include <string>
#include <vector>

// 配色表和 typix-launcher / pjournal / reader 是同一份。四个程序读同一个
// ~/.pjournal-lvgl/settings/theme,主题一改必须一起变,所以这张表只能各抄一份 ——
// 这是本工程刻意重复的唯一一处。以后那边加主题这里也要跟着加。
struct Theme {
    lv_color_t bg;
    lv_color_t fg;
    lv_color_t muted;
    lv_color_t accent;
    lv_color_t heading;
};

struct ThemeDef {
    const char *id;
    const char *label;
    uint32_t bg, fg, muted, accent, heading;
};

const ThemeDef *theme_def(const std::string &id);
const std::vector<ThemeDef> &theme_table();
const ThemeDef &theme_current();

// 按当前 g_settings.theme() 刷一遍 g_theme。
void theme_reload();

// 卡片底色 / 分隔线 / 选中底色 —— 都从 bg↔fg 插值推,不占表里的列。
lv_color_t theme_card();      // 比 bg 略微偏向 fg 的一层
lv_color_t theme_card_hi();   // 再重一点(选中态)
lv_color_t theme_line();      // 细分隔线

// 把两个颜色按 t(0..1)线性混合。
lv_color_t color_mix(lv_color_t a, lv_color_t b, int t_percent);

extern Theme g_theme;
