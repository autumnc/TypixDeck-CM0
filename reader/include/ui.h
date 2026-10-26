#pragma once

#include <string>

// 建根屏、扫字体、按共享设置挑主题和界面字号。main() 在 lv_init 之后调一次。
void ui_init();

// 设置里的主题/界面字号/字体改了之后重建 —— 字号变了所有间距都要跟着变,
// 所以是整屏重来一遍。
void ui_reload();

// 重画当前屏。app_tick() 在 dirty 时调,可重复调。
void ui_render();

// 主循环每圈调一次(不必等 dirty)。记阅读时长、把攒下的成就提示弹出来。
void ui_tick();

// 键盘。浮层(电源菜单 / 背光条)先吃,没吃掉才轮到当前屏。
void ui_handle_key(int key);

// 触摸。命中的控件由界面自己维护的命中表决定。
void ui_handle_tap(int x, int y);

// 触摸拖动。转给当前屏的滚动 —— 这一屏没有可滚内容就当没发生。
void ui_handle_drag(int dy);

// 长按 / 选字拖动 / 松手(见 app.h 里那一组)。只有阅读页吃长按。
bool ui_handle_long_press(int x, int y);
void ui_handle_select_move(int x, int y);
void ui_handle_select_end();

// 打开一本书并切到阅读页。chapter/char_offset 是恢复位置(见 reader_page.h)。
// 这本书已经在读的话只是切回阅读页,不挪位置。失败时不换屏,只弹一条提示。
bool ui_open_reader(const std::string &path, int chapter = 0, int char_offset = 0);

// 跳到某本书的某个位置并切到阅读页。和 ui_open_reader 只差一点:书已经开着的时候
// 也要真的挪过去 —— 「笔记」那一屏点一条就是「带我去看看当时划的是哪儿」,而书架
// 上再点一次同一本书要的恰恰是「留在原地接着读」。
bool ui_open_reader_at(const std::string &path, int chapter, int char_offset);

// 书从磁盘上没了(书架里删掉)之后的收尾:正开着的就是这本的话,先把这一场阅读
// 结账,再关掉阅读页 —— 阅读页不该攥着一本已经不在的文件。
void ui_close_book(const std::string &path);

// 退出前收尾:把当前阅读进度、统计数据落盘。
void ui_shutdown();

// 底部提示条上的一句话,几秒后自己消失。任何线程都能调。
void ui_notice(const std::string &text);

// 界面 chrome 的像素缩放。基准字号是 27 —— 设备上的界面字默认 34,所以界面上
// 写死的纵向尺寸都要过这里,字号调大了才不会被正文盖住。
int ui_px(int base);

// 当前界面字号下的一行文字高度。
int ui_line_h();

// 主页那几个 tab 的内容区上下边界:上面让开标题栏,下面让开 tab 栏。
int ui_home_top();
int ui_home_bottom();
