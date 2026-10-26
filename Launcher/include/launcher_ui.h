#pragma once

#include <string>

// 界面层。main.cpp 只碰这几个:建界面、跑一拍、拿「用户选了哪个 app」、写错误提示。
//
// preselect:预先选中的 app 名(一般是上次用的那个,可能不存在或为空),只是把光标放上去,
// 不自动启动 —— 开机停在网格上等用户自己选。
void launcher_ui_create(const std::string &preselect);
void launcher_ui_tick();
bool launcher_ui_should_quit();

// 用户在界面上按了 Enter 要启动某个 app 时返回它的路径(取走即清空)。**不在这里 exec**:
// exec 之后这个进程就没了,而「写 running 标记」必须在 exec 之前落盘,所以由 main.cpp
// 按「取请求 → 写状态 → exec」的顺序做。路径就是 $HOME/Apps/<名字>,名字取 basename。
std::string launcher_ui_take_launch_request();

// exec 失败(权限、格式不对)时把原因写到状态栏,界面不崩,用户还能选别的。
void launcher_ui_set_error(const std::string &msg);
