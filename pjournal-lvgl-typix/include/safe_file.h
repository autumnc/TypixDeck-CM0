#pragma once

#include <string>

bool file_exists(const std::string &path);
bool ensure_dir_path(const std::string &path);
bool safe_write_file(const std::string &path, const std::string &content);
void repair_safe_write_file(const std::string &path);
std::string read_whole_file(const std::string &path);

// 编辑区上报(给小智语音服务用)。
//
// 「编辑区长按空格 = 录音转文字插进正文」和「非编辑区长按空格 = 叫小智」必须分开,而
// 只有 app 自己知道光标此刻在不在输入框里。约定:进文本输入区时把自己的 PID 写进
// ~/.typix-voice/state/edit_pid,离开写 0。
//
// 读取方(voice-agent 的 edit_mode.cpp)只认「那个 PID 还活着,并且就是当前占着 /dev/fb0
// 的进程」,所以 app 崩在编辑区留下的陈旧文件不会被误判,不需要任何清理。
//
// 每次界面重画都调没关系:内部只在值真的翻面时才落盘。
void report_edit_mode(bool editing);
