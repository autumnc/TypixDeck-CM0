#include "download.h"

#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <system_error>
#include <thread>

#include "http.h"
#include "media.h"
#include "network.h"
#include "store.h"

namespace fs = std::filesystem;

// 队列由互斥量护着,真正的传输在后台线程上跑(见 include/download.h)。主线程永远
// 不加锁等网络:它只拿 snapshot() 的快照,变化靠 poll_event() 那个信号。
//
// 一次只下一首。一条任务从头到尾只有四种状态,和 Go 版逐字对应:
//   pending → active → done / failed
// 断网时把正在认领的那条放回 pending 就整个停下来,不做注定失败的传输;
// 联网恢复后 kick() 再接着跑。失败的那条留在队列里等用户点重试。

namespace downloader {

namespace {

std::mutex g_mutex;
std::condition_variable g_cv;
std::vector<DownloadTask> g_tasks;
std::string g_dir;
std::string g_queue_path;
int g_br = 320000;
// 队列有变化,界面该重画了。只在 g_mutex 里读写。
bool g_event = false;
// 下载线程的唤醒位/退出位,同样只在 g_mutex 里读写。
bool g_wake = false;
bool g_stop = false;
std::thread g_worker;

DownloadResolver g_resolve;

// 正在传的那条。0 表示空闲。删掉/清空正在传的那条时靠它认出「该断的是这一条」。
int64_t g_active_id = 0;
// 置位后 http_download_to_file 里的 ContentReceiver 会返回 false 把连接掐掉。
std::atomic<bool> g_cancel{false};

int index_of_locked(int64_t id) {
    for(size_t i = 0; i < g_tasks.size(); i++)
        if(g_tasks[i].id == id) return (int)i;
    return -1;
}

// 队列变了就置位,主线程下次 poll_event() 会看到。
void notify() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_event = true;
}

// 落盘。快照在 g_mutex 里抱走,文件 I/O 在外头做 —— 一次慢写入不会卡住界面线程的
// snapshot()。也正因为快照是写的时候才取的,晚到的写者写的是最新状态,不会把新的
// 盖回去(Go 版把 persistMu 和 mu 分开也是为了这个)。失败原因写进 error。
bool persist(std::string *error = nullptr) {
    std::vector<DownloadTask> copy;
    std::string path;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if(g_queue_path.empty()) return true;
        copy = g_tasks;
        path = g_queue_path;
    }
    std::string local;
    if(save_downloads(path, copy, local)) return true;
    if(error) *error = local;
    return false;
}

// 叫醒下载线程:有活干了。
void signal_worker() {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_event = true;
        g_wake = true;
    }
    g_cv.notify_all();
}

// 失败原因。压缩空白(HTTP 库的报错常带换行),再按字截到 60 —— 这条要进
// downloads.json,不截的话一个超长报错能把存档顶大。
std::string failure_text(const std::string &error) {
    std::string flat;
    for(char c : error) {
        const bool space = c == ' ' || c == '\t' || c == '\n' || c == '\r';
        if(space) {
            if(!flat.empty() && flat.back() != ' ') flat.push_back(' ');
        } else {
            flat.push_back(c);
        }
    }
    while(!flat.empty() && flat.back() == ' ') flat.pop_back();

    size_t count = 0;
    size_t i = 0;
    while(i < flat.size() && count < 60) {
        const unsigned char c = (unsigned char)flat[i];
        size_t len = 1;
        if((c & 0xE0) == 0xC0) len = 2;
        else if((c & 0xF0) == 0xE0) len = 3;
        else if((c & 0xF8) == 0xF0) len = 4;
        if(i + len > flat.size()) break;  // 尾巴上有个截断的字节,丢掉
        i += len;
        count++;
    }
    if(i < flat.size()) return flat.substr(0, i) + "...";
    return flat;
}

// 一条任务:先写同专辑目录下的 .netease-<id>.tmp,下完再改名。
// 中途断线/取消留下的是 tmp,「清理下载缓存」那条 .netease-*.tmp 规则正好扫得掉;
// 要是直接往目标文件名里写,半首歌会被本地音乐扫描当成一首能播的歌。
bool fetch_one(const std::string &directory, const Song &song, const std::string &url,
               std::string &path, std::string &err) {
    if(directory.empty()) {
        err = "下载目录未配置";
        return false;
    }
    const std::string target = download_target_path(directory, song);
    const fs::path parent = fs::path(target).parent_path();
    std::error_code ec;
    if(!parent.empty()) {
        fs::create_directories(parent, ec);
        if(ec) {
            err = "无法创建专辑目录";
            return false;
        }
    }
    const std::string tmp =
        (parent / (".netease-" + std::to_string(song.id) + ".tmp")).string();
    if(!http_download_to_file(url, tmp, err, &g_cancel)) {
        fs::remove(tmp, ec);
        return false;
    }
    fs::rename(tmp, target, ec);
    if(ec) {
        fs::remove(tmp, ec);
        err = "改名失败";
        return false;
    }
    path = target;
    return true;
}

struct Claimed {
    bool ok = false;
    Song song;
    int64_t id = 0;
    int br = 0;
    std::string dir;
};

Claimed claim_next() {
    Claimed task;
    std::lock_guard<std::mutex> lock(g_mutex);
    for(size_t i = 0; i < g_tasks.size(); i++) {
        if(g_tasks[i].state != DownloadState::Pending) continue;
        g_tasks[i].state = DownloadState::Active;
        g_tasks[i].error.clear();
        task.ok = true;
        task.song = g_tasks[i].song;
        task.id = g_tasks[i].id;
        task.br = g_br;
        task.dir = g_dir;
        g_active_id = task.id;
        g_cancel = false;
        g_event = true;
        break;
    }
    return task;
}

// 离线:把认领过的放回 pending,让别的启动时机再捡起来。
void release(int64_t id) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if(g_active_id == id) g_active_id = 0;
    const int index = index_of_locked(id);
    if(index >= 0) g_tasks[index].state = DownloadState::Pending;
}

void finish(int64_t id, const std::string &path, const std::string &error) {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if(g_active_id == id) g_active_id = 0;
        const int index = index_of_locked(id);
        // 传输途中这条被删了/清空了:什么都不用改(remove/clear 已经落过盘)。
        if(index < 0) return;
        if(!error.empty()) {
            g_tasks[index].state = DownloadState::Failed;
            g_tasks[index].path.clear();
            g_tasks[index].error = failure_text(error);
        } else {
            g_tasks[index].state = DownloadState::Done;
            g_tasks[index].path = path;
            g_tasks[index].error.clear();
        }
    }
    persist();
    notify();
}

void worker_loop() {
    for(;;) {
        {
            std::unique_lock<std::mutex> lock(g_mutex);
            g_cv.wait(lock, [] { return g_stop || g_wake; });
            if(g_stop) return;
            g_wake = false;
        }
        for(;;) {
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                if(g_stop) return;
            }
            const Claimed task = claim_next();
            if(!task.ok) break;
            // 断网就别一条条把队列耗光:放回去,停下整个队列等 kick。
            if(!network_available()) {
                release(task.id);
                notify();
                break;
            }
            std::string url;
            std::string err;
            std::string path;
            bool ok = g_resolve && g_resolve(task.song, task.br, url, err);
            if(ok) ok = fetch_one(task.dir, task.song, url, path, err);
            else if(err.empty()) err = "取播放链接失败";
            finish(task.id, ok ? path : std::string(), ok ? std::string() : err);
        }
    }
}

}  // namespace

void configure(const std::string &directory, const std::string &queue_path) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_dir = directory;
    g_queue_path = queue_path;
}

void set_quality(int br) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_br = br;
}

void set_resolver(DownloadResolver resolver) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_resolve = std::move(resolver);
}

void start() {
    if(g_worker.joinable()) return;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_stop = false;
        g_wake = true;  // 恢复回来的 pending 条目要开跑,不等谁先 kick 一下
    }
    g_worker = std::thread(worker_loop);
}

void stop() {
    if(!g_worker.joinable()) return;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_stop = true;
        g_wake = true;
        g_cancel = true;  // 正在传的那条立刻断开,不等它把几 MB 收完
    }
    g_cv.notify_all();
    g_worker.join();
    g_worker = std::thread();
}

bool restore(std::string &err) {
    std::vector<DownloadTask> loaded;
    if(!load_downloads(g_queue_path, loaded, err)) return false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for(DownloadTask &task : loaded) {
            if(task.id == 0 || task.state == DownloadState::Done) continue;
            if(index_of_locked(task.id) >= 0) continue;
            g_tasks.push_back(std::move(task));
        }
    }
    notify();
    return true;
}

std::vector<DownloadTask> snapshot() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_tasks;
}

bool poll_event() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if(!g_event) return false;
    g_event = false;
    return true;
}

bool enqueue(const Song &song, bool &added, std::string &err) {
    added = false;
    if(song.id == 0 || song.local) return true;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const int index = index_of_locked(song.id);
        if(index >= 0 && g_tasks[index].state != DownloadState::Failed) return true;
        if(index >= 0) {
            g_tasks[index].state = DownloadState::Pending;
            g_tasks[index].error.clear();
        } else {
            DownloadTask task;
            task.id = song.id;
            task.song = song;
            task.state = DownloadState::Pending;
            g_tasks.push_back(std::move(task));
        }
    }
    std::string save_error;
    persist(&save_error);
    signal_worker();
    added = true;
    err = save_error;
    return true;
}

bool retry(int64_t id) {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const int index = index_of_locked(id);
        if(index < 0 || g_tasks[index].state != DownloadState::Failed) return false;
        g_tasks[index].state = DownloadState::Pending;
        g_tasks[index].error.clear();
    }
    persist();
    signal_worker();
    return true;
}

bool remove(int64_t id) {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const int index = index_of_locked(id);
        if(index < 0) return false;
        // 删的正好是正在传的那条就把它掐掉。掐掉之后 finish() 找不到这条,自然
        // 什么都不改;临时文件由 fetch_one 自己删。
        if(g_tasks[index].state == DownloadState::Active && g_active_id == id) g_cancel = true;
        g_tasks.erase(g_tasks.begin() + index);
    }
    persist();
    notify();
    return true;
}

void clear() {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if(g_active_id != 0) g_cancel = true;
        g_tasks.clear();
    }
    persist();
    notify();
}

// 联网恢复后调它。Go 版这里只 notify_ui + 唤醒下载线程,不落盘 —— 状态没变。
void kick() { signal_worker(); }

}  // namespace downloader
