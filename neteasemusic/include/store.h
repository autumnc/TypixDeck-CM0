#pragma once

#include "models.h"

#include <string>
#include <vector>

// 音质表 —— 和 Go 版的 qualityOptions 一字不差,顺序也别改(默认 index 2)。
extern const AudioQuality kQualityOptions[];
extern const int kQualityCount;
int default_quality_index();
// 认不出来的 br 一律回默认档,免得存档里一个手改的数字把界面顶到界外。
int quality_index_for_br(int br);

// EQ 预设。Filter 那串是 ffmpeg 的 equalizer 语法,解析成 RBJ peaking biquad 用。
extern const EQPreset kEqOptions[];
extern const int kEqCount;
int eq_index_for_filter(const std::string &filter);

// 默认字号。界面上的间距/行高一律按它等比缩放(见 ui_px),所以这个数一次
// 只该有一处定义 —— 状态、存档、界面兜底三边对不上的话,第一次存盘就会把
// 用户看到的字号悄悄改掉。
constexpr int kDefaultFontSize = 40;

// settings.json。字段名沿用 Go 版(quality_br / eq),font_size 是新加的 ——
// 原版「自动挂起」在 TypixDeck 上没有对应的守护进程,换成了字号(见方案偏离 #3)。
struct StoredSettings {
    int quality_br = 320000;
    int eq = 0;
    int font_size = kDefaultFontSize;
};

// queue.json。Song 的字段名照抄 Go 的结构体名,Duration 是**纳秒**(Go 的
// time.Duration 就是这么落盘的),不是毫秒 —— 读的时候别忘除 1e6。
struct StoredQueue {
    std::vector<Song> songs;
    int current = -1;
};

bool load_settings(const std::string &path, StoredSettings &out, std::string &err);
bool save_settings(const std::string &path, const StoredSettings &settings, std::string &err);
// 文件不存在不算错(第一次跑就是这样),out 保持空表、current = -1。
bool load_queue(const std::string &path, StoredQueue &out, std::string &err);
// 空表 = 删掉文件,不留一个空数组在那。
bool save_queue(const std::string &path, const std::vector<Song> &songs, int current,
                std::string &err);

// volume.json:{"volume": N}。读不出来给 fallback。
int load_volume(const std::string &path, int fallback);
bool save_volume(const std::string &path, int volume);

// downloads.json:{"tasks":[{id,song,state,path,error}]}。只存没做完的 —— 下完的
// 文件已经在盘上了,留着这份记录只会让文件无限长大。中断的任务重回 pending,
// 下次启动接着下;失败的原样留着,等用户按重试。
bool load_downloads(const std::string &path, std::vector<DownloadTask> &out, std::string &err);
bool save_downloads(const std::string &path, const std::vector<DownloadTask> &tasks,
                    std::string &err);
