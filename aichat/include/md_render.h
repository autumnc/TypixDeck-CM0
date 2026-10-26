#pragma once

#include <lvgl.h>

#include <string>
#include <vector>

// 一条消息的 markdown 渲染。复用 pjournal 的行级解析(markdown.cpp)和它那套
// 「排版自己算、标签只负责画一小段」的做法 —— 这样行内样式、代码围栏、分隔线、
// 反白块的位置能天然对齐。
//
// 和 pjournal 只读阅读视图的区别:那里整篇文档共用一个大标签池,每次重绘全量重建;
// 聊天窗里消息是一条一条来的,流式回复时每一小段都要重画,全量重绘会把整个会话
// 拖成 O(消息数) 次/秒。所以这里一条消息一个 MdBlock,各自带自己的标签池,
// 流式时只动最后那一条。

struct MdTheme {
    lv_color_t bubble;   // 气泡底色
    lv_color_t fg;
    lv_color_t muted;
    lv_color_t accent;
    lv_color_t heading;
    lv_color_t code_bg;   // 代码围栏整行的底色
};

struct MdFonts {
    const lv_font_t *regular = nullptr;
    const lv_font_t *bold = nullptr;     // 为空则用伪粗体(同一段画两遍、偏移 1px)
    const lv_font_t *italic = nullptr;   // 为空则退回正体
};

// 全进程一套,进程内所有 block 共用。换字号后必须把已有的 block 全部 set_text 一遍。
void md_set_fonts(const MdFonts &f);

struct MdBlock;

// parent 里建一个气泡。width 是气泡外框宽度(含内边距),pad 是内边距 + 圆角。
MdBlock *md_block_create(lv_obj_t *parent, const MdTheme &th, int width, int pad);
void md_block_destroy(MdBlock *b);
lv_obj_t *md_block_obj(MdBlock *b);

void md_block_set_text(MdBlock *b, const std::string &md);
// 排完之后的气泡高度/宽度(含内边距),调用方拿它做手工排布。
int md_block_height(MdBlock *b);
int md_block_width(MdBlock *b);
// 内容区宽度(去掉内边距),写文本时想要固定的换行宽度就用它。
int md_block_text_width(MdBlock *b);
