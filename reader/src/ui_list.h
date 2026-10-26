#pragma once

#include <lvgl.h>

#include <functional>
#include <string>
#include <vector>

// 竖排列表面板:一个标题 + 若干行,带光标和自动滚动。书架、目录、字体选择、设置项
// 都用它 —— 这几处的交互完全一样(上下移动、回车选中、Esc 退出),差别只在行内容。
namespace ui_list {

struct Row {
    std::string label;
    // 右侧的次要文字(文件大小、页码、当前取值……),留空就不画。
    std::string value;
    // 置 false 的行画成灰的、光标跳过。分组小标题就靠它。
    bool enabled = true;
};

struct Model {
    std::string title;
    std::vector<Row> rows;
    int sel = 0;
    int scroll = 0;

    // 一个可选行都没有时返回 false —— 这时整块面板都别画。
    bool usable() const;
    // 把 sel 挪到第一个可选行,并让 scroll 把 sel 框在可见区里。
    void clamp(int visible);
};

// 面板的纵向排版参数。可见行数得在 clamp() 之前算出来,所以 draw() 和这里必须是
// 同一个算法。
int row_height();
int visible_rows(int top, int bottom);
// 整块面板的顶端/底端(top 之上留给屏自己的标题栏)。底端是可见区的下边界。
void draw(lv_obj_t *parent, const Model &m, int top, int bottom,
          std::function<void(int)> on_tap = nullptr);
// 吃一个键。回车返回选中的行下标,取消返回 -1,其余返回 -2(没动作)。
int key(Model &m, int k, int visible);

}  // namespace ui_list
