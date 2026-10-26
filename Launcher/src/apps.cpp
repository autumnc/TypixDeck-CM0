#include "apps.h"

#include "settings.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <lvgl.h>
#include <sys/stat.h>
#include <unistd.h>

std::string apps_dir() {
    return home_dir() + "/Apps";
}

static std::string state_dir() {
    return home_dir() + "/.typix-launcher";
}

static std::string lower_copy(const std::string &s) {
    std::string out = s;
    for(char &c : out) c = (char)tolower((unsigned char)c);
    return out;
}

// 图标只按名字里的关键字认,认不出给一个通用的播放键 —— 一份不带配置的约定,
// 用户想让某个 app 换图标,改文件名就行了。
//
// 注意别用 LV_SYMBOL_EDIT:它指向 U+F304,而 Go-LavaPropo-NF 在这个码位上放的是
// 一个八角星(不是铅笔),画出来和"写日记"毫无关系。铅笔在本字体里是 U+F040。
// 同理 LVGL 没有"书"这个符号,用 U+F02D。
static const char *kIconEdit = "\xEF\x81\x80";   // U+F040 pencil
static const char *kIconBook = "\xEF\x80\xAD";   // U+F02D book
// 用户 2026-09-24 补进 Go-LavaPropo-NF-R.ttf 的 flomo 图标(U+F1AF1,补充平面)。
// 只有正文字体有它;启动器图标本来就画在正文字体上,不涉及粗体回退。
static const char *kIconFlomo = "\xF3\xB1\xAB\xB1";   // U+F1AF1
// Nerd Font 的终端字形:方框里一个 >_。终端原来借 LV_SYMBOL_KEYBOARD,那是「输入
// 设备」不是「终端」,和旁边几台机器的键盘图标凑一起分不出来。
static const char *kIconTerm = "\xEE\x9E\x95";   // U+E795 terminal
// 机器人头。AI 聊天原先和「任务」一样落到兜底的播放键,两个格子长得一模一样;
// 单拿一个气泡出来只能说明「聊天」,说明不了对面是模型,所以用机器人头。
static const char *kIconAiChat = "\xF3\xB0\x9A\xA9";   // U+F06A9 md-robot
// 勾 + 条目行,清单类图标里含义最直白的一个。
static const char *kIconTasks = "\xEF\x82\xAE";   // U+F0AE fa-tasks
// 太阳半掩在云后。天气以前没在这张表里,落到兜底的播放键上,一格三角和"天气"毫无关系。
// 同区段的 weather-day_sunny(E30D)更干净但只是个太阳,day_cloudy 一眼就是"天气预报"。
static const char *kIconWeather = "\xEE\x8C\x82";   // U+E302 weather-day_cloudy
// 摊开的书页 + 中间条目线 —— 参考书/辞典。不能借 kIconBook(U+F02D 是闭合书本,
// "阅读"在用),两支书形挨在一起分不出来。
static const char *kIconDict = "\xEE\xAA\xA4";   // U+EAA4 codbook
// 用户 2026-09-27 自己描进 Go-LavaPropo-NF-R.ttf 的 B 站 logo:电视 + 两根天线 + 两只眼
// (U+F1AF2,补充平面)。之前在 nerd font 里借的是 fa-tv —— 那台电视没天线没眼睛,和旁边
// 天气/终端那些 NF 图标凑一起只是"又一个方框",认不出是 B 站。墨迹 0.757×0.674 em,
// 宽高比 1.12,在安全线内(见 pjournal-lvgl-ui-scaling-rule 里那批实测)。
static const char *kIconBili = "\xF3\xB1\xAB\xB2";   // U+F1AF2
// 场记板(斜条纹打板)。「视频」以前不命中任何关键字,落到兜底的播放三角上,和所有认不出
// 名字的 app 长得一模一样;NF 里的胶片类字形多是闭合方框,缩到格子大小和「文件」分不出来,
// 打板斜条纹的轮廓最独特。墨迹 0.692×0.557 em,宽高比 1.24,和现有那批同量级
// (天气 1.28 是最宽的一个)。
static const char *kIconMovie = "\xF3\xB0\x8E\x81";   // U+F0381 md-movie

static const struct { const char *key; const char *sym; } kIconHints[] = {
    {"浮墨", kIconFlomo},         {"flomo", kIconFlomo},
    {"日记", kIconEdit},          {"journal", kIconEdit},
    {"diary", kIconEdit},         {"write", kIconEdit},
    {"音乐", LV_SYMBOL_AUDIO},    {"music", LV_SYMBOL_AUDIO},
    {"歌", LV_SYMBOL_AUDIO},      {"listen", LV_SYMBOL_AUDIO},
    {"书", kIconBook},            {"读", kIconBook},
    {"book", kIconBook},          {"read", kIconBook},
    {"词典", kIconDict},          {"dict", kIconDict},
    {"设置", LV_SYMBOL_SETTINGS}, {"config", LV_SYMBOL_SETTINGS},
    {"终端", kIconTerm},          {"term", kIconTerm},
    {"shell", kIconTerm},
    {"聊天", kIconAiChat},        {"chat", kIconAiChat},
    {"机器人", kIconAiChat},      {"gpt", kIconAiChat},
    {"任务", kIconTasks},         {"task", kIconTasks},
    {"todo", kIconTasks},         {"gtd", kIconTasks},
    {"文件", LV_SYMBOL_DIRECTORY},{"file", LV_SYMBOL_DIRECTORY},
    {"天气", kIconWeather},       {"weather", kIconWeather},
    {"哔哩", kIconBili},          {"bilibili", kIconBili},
    {"视频", kIconMovie},         {"video", kIconMovie},
    {"movie", kIconMovie},
};

static std::string icon_for(const std::string &name) {
    const std::string low = lower_copy(name);
    for(const auto &h : kIconHints) {
        // 中文关键字按原样比,拉丁关键字用小写比(上面的表里已经全是小写)
        if(name.find(h.key) != std::string::npos || low.find(h.key) != std::string::npos)
            return h.sym;
    }
    return LV_SYMBOL_PLAY;
}

static bool executable_file(const std::string &path) {
    struct stat st {};
    if(stat(path.c_str(), &st) != 0) return false;
    return S_ISREG(st.st_mode) && (st.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH));
}

// 启动器自己也躺在 ~/Apps 里,不能把自己列出来(选了就是 exec 自己,递归到死)。
static std::string self_realpath() {
    char buf[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if(n <= 0) return std::string();
    buf[n] = '\0';
    char real[PATH_MAX];
    return realpath(buf, real) ? std::string(real) : std::string(buf);
}

std::vector<AppEntry> apps_scan() {
    std::vector<AppEntry> out;
    const std::string dir = apps_dir();
    DIR *d = opendir(dir.c_str());
    if(!d) return out;
    const std::string self = self_realpath();
    dirent *de = nullptr;
    while((de = readdir(d)) != nullptr) {
        std::string name = de->d_name;
        if(name == "." || name == ".." || name[0] == '.') continue;
        const std::string path = dir + "/" + name;
        if(!executable_file(path)) continue;
        // 软链指到自己的情况也一并挡掉(~/Apps/launcher -> launcher)
        if(!self.empty()) {
            char real[PATH_MAX];
            if(realpath(path.c_str(), real) && self == real) continue;
        }
        out.push_back({name, path, icon_for(name)});
    }
    closedir(d);
    std::sort(out.begin(), out.end(),
              [](const AppEntry &a, const AppEntry &b) { return a.name < b.name; });
    return out;
}

std::string launcher_state_read(const char *name) {
    FILE *f = fopen((state_dir() + "/" + name).c_str(), "rb");
    if(!f) return std::string();
    std::string out;
    char buf[256];
    size_t n = 0;
    while((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
    fclose(f);
    while(!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return out;
}

void launcher_state_write(const char *name, const std::string &value) {
    const std::string dir = state_dir();
    mkdir(dir.c_str(), 0755);   // 已经有了就失败,无所谓
    const std::string path = dir + "/" + name;
    int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if(fd < 0) return;
    if(!value.empty()) {
        ssize_t n = write(fd, value.data(), value.size());
        (void)n;
    }
    // 一定要 fsync:这个文件是用来告诉「下一次启动」要不要自动进 app 的,
    // 写完就 exec,目标 app 崩在 exec 之后、数据还在页缓存里的话就白写了。
    fsync(fd);
    close(fd);
}

void launcher_state_remove(const char *name) {
    remove((state_dir() + "/" + name).c_str());
}
