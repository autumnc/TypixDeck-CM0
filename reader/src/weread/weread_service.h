#pragma once

#include <cstdint>
#include <string>
#include <vector>

// 微信读书的后台服务。上游那套 WeReadClient::Operation 是个协作式状态机:每一步
// step() 同步跑一小段(可能是一次阻塞的 TLS 往返),返回一个事件。这里把它整条搬到
// 一条 worker 线程上,界面线程只管读快照 —— 快照由 worker 通过 app_post 放好,所以
// 界面侧没有任何锁,也不会有半更新状态。
//
// 命令走另一条队列(界面 → worker)。需要用户输入的场合(选章节范围、选进度以谁为
// 准)会让 op 停在原地、worker 回到命令循环等着,不会占着线程空转。
//
// 数据落盘全在上游那套里:HAL 路径 /.crosspoint/weread 由 shim 的 HalStorage 换
// 成 ~/.typix-reader/weread,shelf.bin / session.bin / 章节 / 打包好的 EPUB 都在
// 那里。

namespace weread_service {

enum class Phase {
    Idle,        // 还没动过(或者刚退出登录)
    Disclaimer,  // 首次使用,先接受免责声明
    Login,       // 二维码已生成,等扫码
    Shelf,       // 书架就绪
    Detail,      // 详情就绪
    Chapters,    // 章节列表就绪,等选范围
    Download,    // 下载中
    Browse,      // 划线/书评就绪
    SyncChoice,  // 进度冲突,等选以谁为准
    Error,
};

struct ShelfItem {
    std::string title;
    std::string author;
    bool downloaded = false;
};

struct ChapterItem {
    std::string title;
    uint32_t index = 0;
    uint32_t words = 0;
    bool on_device = false;
};

struct BrowseItem {
    std::string text;
    std::string chapter;
    std::string author;
    uint32_t heat = 0;
    uint32_t rating = 0;
};

// ---- 生命周期 ----
void start();
void stop();

// ---- 命令(界面线程调,投给 worker) ----
void accept_disclaimer();
void sync_shelf(bool with_covers);      // 登录(需要的话)并同步书架
void logout();
void load_shelf_from_disk();            // 不联网,直接读本地 shelf.bin
void open_detail(std::size_t shelf_index);
// 重画详情页(不联网)。看划线/简介那一类子页退回来时用 —— 那些子页会把阶段顶掉,
// 得有个办法把阶段拨回 Detail。
void refresh_detail();
void begin_download(bool whole_book);   // whole_book=false 时进 Chapters 等选范围
void set_chapter_range(uint32_t first, uint32_t last);
void cancel();
void load_browse(int kind);             // 0 热门划线 1 我的划线 2 热门书评

// 与云端比对。fraction 是全书比例,不知道就传负的 —— 那时用 toc_index/char_offset
// 拿本地 EPUB 的目录换算。书正开在阅读页里时界面知道 fraction,直接给最准。
void sync_progress(float fraction, uint32_t toc_index, uint32_t char_offset);
// 进度冲突时选方向。要和上一次 Compare 用同一组本地位置,所以这边不用再给参数。
void resolve_sync(bool upload_local);

// ---- 状态(仅界面线程读) ----
Phase phase();
const std::string &message();
const std::string &qr_url();
int progress_percent();                 // <0 表示进度不确定
const std::string &progress_text();
const std::vector<ShelfItem> &shelf();
const std::vector<ChapterItem> &chapters();
const std::vector<BrowseItem> &browse();
bool browse_limited();
// browse() 里装的是哪一类;还没装好是 -1。
int browse_kind();

// 当前详情页那本书。cover_path / book_path 都是真实文件系统路径(LVGL 用
// "S:" + 这个路径读图),没有就为空串。
const std::string &book_title();
const std::string &book_author();
const std::string &book_intro();
const std::string &book_cover_path();
const std::string &book_path();
bool book_on_device();
int book_rating();
int book_rating_count();

// 进度同步结果那一行字。
const std::string &sync_text();

// 进度同步选了「以云端为准」之后要跳到的那一章(微信读书目录里的下标)。取走即清,
// 没有就返回 -1。界面拿到之后自己把「第几章」换算成本地 EPUB 的 spine 下标。
int take_pending_jump();

}  // namespace weread_service
