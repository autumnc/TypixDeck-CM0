#pragma once

#include <lvgl.h>

#include <cstdint>
#include <string>
#include <vector>

// 配色表和 typix-launcher / pjournal / 阅读器 / 浮墨 是同一份,读的也是同一个
// ~/.pjournal-lvgl/settings/theme(一键一文件,内容是主题 id)。主题一改全系统一起
// 变,所以这张表只能各抄一份 —— 以后那边加主题,这里也得跟着加一条。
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

const std::vector<ThemeDef> &theme_table();
// 认不出的 id 一律退回第一套(dark),和其它 app 的 shared("theme", "dark") 一致。
const ThemeDef *theme_def(const std::string &id);
const ThemeDef &theme_current();
int theme_index();

// 启动时读一次共享设置。文件不在 / 是空的 / 认不出来 → dark。
void theme_load();
// 切到第 index 套(越界钳住)并写回共享设置 —— 启动器和别的 app 跟着一起变。
void theme_set_index(int index);

extern Theme g_theme;
