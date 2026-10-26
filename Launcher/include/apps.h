#pragma once

#include <string>
#include <vector>

// $HOME/Apps 下的一个可执行文件。显示名就是文件名本身 —— 名字由用户起(想显示「日记」
// 就把那个文件叫「日记」),不做后缀/连字符的猜测式美化,免得跟用户预期打架。
struct AppEntry {
    std::string name;
    std::string path;
    std::string icon;   // Nerd Font / LVGL 符号,按名字里的关键字挑,认不出给播放键
};

// $HOME/Apps 的绝对路径。目录不存在也返回,不负责创建。
std::string apps_dir();

// 扫 $HOME/Apps:普通文件或软链、有可执行位、且不是启动器自己,按名字排序。
std::vector<AppEntry> apps_scan();

// ~/.typix-launcher/<name> 这种「一键一文件」的小状态。写的时候 fsync 过 ——
// 状态必须在换进程之前真落到盘上,否则目标 app 立刻崩掉时会看不见它。
std::string launcher_state_read(const char *name);
void launcher_state_write(const char *name, const std::string &value);
void launcher_state_remove(const char *name);
