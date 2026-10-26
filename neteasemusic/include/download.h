#pragma once

#include "models.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// 下载队列。Go 版是一个后台 goroutine 一条一条地下;这边结构一样:队列由互斥量
// 护着,主线程只拿快照,真正的传输在下载线程上跑。
//
// 界面和它之间只走两条线:snapshot() 拿队列,poll_event() 看有没有变化要重画。
namespace downloader {

// 取播放直链这一步要 API(和它带着的 cookie),队列本身不认识 API,所以由外面注入。
// 返回 false 时 err 里是记进任务的原因。start() 之前装好。
using DownloadResolver =
    std::function<bool(const Song &song, int br, std::string &url, std::string &err)>;

void configure(const std::string &directory, const std::string &queue_path);
void set_quality(int br);
void set_resolver(DownloadResolver resolver);

// 起后台线程开始消化队列。没起之前 enqueue 只是把条目排进去。
void start();

// 收掉下载线程。和 player::stop() 一样必须在 main() 里显式调:进程退出时静态
// 对象析构,一个还 joinable 的 std::thread 会直接 terminate。正在传的那条会被
// 中断,状态留在 Active —— 下次启动时 load_downloads 会把它变回 pending 接着下。
void stop();

// 从 downloads.json 读回来。没做完的排进队列,失败的原样留着。
bool restore(std::string &err);

std::vector<DownloadTask> snapshot();

// 队列有变化(加进来/开始/完成/删掉)就返回 true 并清掉这个信号。
bool poll_event();

// added = false 表示这首歌已经在队列里(且没失败过),不用重复加。
bool enqueue(const Song &song, bool &added, std::string &err);

bool retry(int64_t id);
bool remove(int64_t id);
void clear();

// 重新看一眼队列。联网恢复后调它,把离线时停下的活接着做。
void kick();

}  // namespace downloader
