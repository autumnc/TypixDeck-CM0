#pragma once

#include <lvgl.h>

#include <string>
#include <vector>

#include "engine/page_canvas.h"

// 阅读页:一本打开的书 + 当前章的排版缓存 + canvas 上的当前页。
//
// 三层东西各管各的:
//   OpenBook      容器视图与常驻目录表(第一次打开要建索引,之后读回)
//   ReaderFontSet 阅读字体 + 书里 @font-face 带的各字体族,排版和渲染共用
//   PageCache     一章排一次版,翻页只是从缓存读一条记录再重画
//
// 位置一律对外报「章 + 章内字符偏移」,不报页码 —— 页码只在某一套排版参数下成立,
// 换个字号就全变了,字符偏移在重排之后还能找回来。
//
// 排版目前是同步做的(打开书、跨章时可能卡一两秒),等工作线程 + app_post 那步
// 做进来再挪。
namespace reader_page {

// 目录里的一项。chapter 是 spine 下标,指向的书页不在正文里的给 -1(封面之类)。
struct TocItem {
    std::string title;
    int chapter = -1;
    int depth = 0;
};

// 打开一本书。TXT 会先被包成 EPUB(见 txt_import.h)再交给引擎。
bool open(const std::string &path, int chapter = 0, int char_offset = 0);
bool is_open();
void close();

// 用户打开的那条路径。TXT 报的是 .txt,不是中间产物。
const std::string &path();
const std::string &title();
// 书的作者。书里没写就是空串。
const std::string &author();
// 上次 open() 失败的原因(成功时为空)。
const std::string &error();

// 整页 canvas 是长生命周期的:重建一次要重画上万个字形,所以它一直是 g_root 的
// 第 0 号子对象(永远在最底下)。换到别的屏时把它藏起来,别让下面的书架透出来。
//
// 挂到 parent 上并按当前主题重画。状态栏不在这里画 —— 界面 chrome 归 ui_reader,
// 它读下面那几个访问器自己拼。canvas 会被压到最底层,chrome 自然盖在上面。
void render(lv_obj_t *parent);

void set_visible(bool visible);

// 翻页。到头返回 false —— 跨章也算翻页,所以只有在整本书的最后一页才给 false。
bool next_page();
bool prev_page();

void goto_beginning();
void goto_end();
// 跳到某一章的开头 / 某一章里某个字符偏移处(位置恢复与书签都用后者)。
bool goto_chapter(int chapter);
bool goto_char(int chapter, int char_offset);

// 目录(整本,不是当前章)。
std::vector<TocItem> toc();

int chapter_index();
int page_index();
int page_count();
int chapter_count();
int toc_count();

// 当前页第一个字符在章内的偏移。存进度、记书签用的就是它。
int char_offset();
// 全书进度。按「第几章 + 本章内第几页」估,不重新排版就能算 —— 章节大小不均的书
// 会有点偏,但翻页时不用等。
int percent();

// 顶部状态栏占掉的高度(设置里关掉状态栏就是 0)。canvas 从这之下开始铺,界面
// chrome 也照这个数画,两边得是同一个值。
int bar_height();

// 页面上的一块方框。坐标以正文 canvas 的左上角为原点 —— 也就是不含状态栏那一条,
// 界面层要画上去得自己加 bar_height()。
//
// 页面上的点落在哪个字上,给章内字符偏移。点在页边距上就取最近的那个字。
// 几何还没算出来(刚翻页、这一帧还没重画)返回 -1。
int char_at(int x, int y);

// 一段字在页面上的外框,一行一个,给顶层画选区用。from/to 是章内字符偏移、闭区间,
// 反着给也行。同行的字合并成一个框 —— 两端对齐时词间空格没有 run 画它,逐字拼会
// 拼出断口。
std::vector<reader::CharRect> char_rects(int from, int to);

// 当前页上的同章脚注链接(引擎 Page::links 里筛出来的)。坐标以正文 canvas 左上角
// 为原点,和 char_rects 一样 —— 界面层要画上去得自己加 bar_height()。
//
// 判据是「这条链接的 #fragment 能在本章的锚点表里解出字符偏移」:纯 #frag 的 href
// 解出来是本章,跨章链接的 fragment 不在本章锚点表里,所以解得出来就等于同章。
// 几何没算出来时是空的。
struct Pin {
    std::string fragment;
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
};
std::vector<Pin> page_links();

// 某个 fragment 那块注文的原文(重扫一遍当前章的 XHTML 取出来)。
// back_char 是注文回指正文那个锚点在本章的字符偏移,跳回去用;-1 表示这条注没有
// 回指(或回指解不出来)。
struct Note {
    std::string marker;         // 锚元素自己的字,如 "〔一〕";锚点直接开在块元素上时为空
    std::string body;           // 块里剩下的原文
    std::string back_fragment;  // 注文里第一条 href="#x" 的 x
    int back_char = -1;
    bool found = false;
};
Note note_text(const std::string &fragment);

// 当前页几何里第一个 / 最后一个字在章内的偏移。几何没算出来返回 -1。键盘选字
// 靠它知道光标能挪到哪儿。
int page_first_char();
int page_last_char();

// 从 at 这个字往上(dir=-1)或往下(dir=+1)挪一行,横向尽量对齐。挪不动返回 -1。
int char_line(int at, int dir);

// 章内 [from, to] 这段原文。存划线笔记时要抄一份选中的字存进笔记文件 —— 列表得
// 直接显示它,不能指望重排之后再回正文里取那一段。
std::string text_range(int from, int to);

// 重画当前页。划线增删改之后叫一声,下一次重画会重新读一遍笔记。
void invalidate();

// 阅读设置(字体/字号/行距/页边距/对齐)改过之后重排当前章,尽量停在原来的位置。
// 排版参数没变的话是空操作。
bool apply_settings();

}  // namespace reader_page
