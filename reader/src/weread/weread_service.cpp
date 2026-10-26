#include "weread/weread_service.h"

#include "app.h"
#include "settings.h"
#include "weread/shim/HalStorage.h"

#include <WeReadBrowse.h>
#include <WeReadClient.h>
#include <WeReadProtocol.h>
#include <WeReadStore.h>

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <unistd.h>

namespace weread_service {

namespace {

// ---------------------------------------------------------------------------
// 主线程侧的快照。只有界面线程读写(worker 通过 app_post 投闭包过来改),所以
// 没有锁 —— 界面画的时候看到的永远是完整的一份。
// ---------------------------------------------------------------------------

Phase g_phase = Phase::Idle;
std::string g_message;
std::string g_qr;
std::string g_progress_text;
int g_progress_pct = -1;
std::vector<ShelfItem> g_shelf;
std::vector<ChapterItem> g_chapters;
std::vector<BrowseItem> g_browse;
bool g_browse_limited = false;
// browse() 里装的是哪一类。界面切类别时靠它分辨「还是上一类的旧数据」和「新的一类
// 已经装好了」—— 服务端那边只认一个 Browse 阶段,分不出来。
int g_browse_kind = -1;
std::string g_sync_text;

std::string g_title, g_author, g_intro, g_cover_path, g_book_path;
bool g_on_device = false;
int g_rating = 0, g_rating_count = 0;

// 进度同步选了「以云端为准」时要跳到的那一章(微信读书目录里的下标)。界面取走
// 就清掉,免得下一帧又跳一次。
int g_pending_jump = -1;

// ---------------------------------------------------------------------------
// 命令队列(界面 → worker)
// ---------------------------------------------------------------------------

struct Command {
    enum class Kind {
        Disclaimer,
        SyncShelf,
        Logout,
        LoadShelf,
        Detail,
        RefreshDetail,
        Download,
        Range,
        Cancel,
        Browse,
        SyncProgress,
        SyncResolve,
        Shutdown,
    };

    Kind kind = Kind::LoadShelf;
    std::size_t index = 0;
    uint32_t first = 0;
    uint32_t last = 0;
    bool flag = false;
    float fraction = -1.0f;
    uint32_t toc_index = 0;
    uint32_t char_offset = 0;
};

std::mutex g_mutex;
std::condition_variable g_cv;
std::deque<Command> g_queue;
bool g_running = false;
std::thread g_thread;

// 界面按了「取消」。worker 每步之前看一眼,置过就换成上游的 cancel()。停在
// AwaitChapterRange 的时候 step() 永远返回 None,得靠 Cancel 命令补一下。
std::atomic<bool> g_cancel_requested{false};

void enqueue(Command cmd) {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if(!g_running) return;
        g_queue.push_back(std::move(cmd));
    }
    g_cv.notify_all();
}

// worker 线程独占的东西。
std::unique_ptr<WeReadClient::Operation> g_op;
WeReadStore::ShelfRecord g_current_book;
bool g_has_current_book = false;
bool g_parked = false;  // op 停在 AwaitChapterRange,等着 setChapterRange

// Compare 那次用的本地位置。用户看完了两边进度再选方向时要拿同一组输入重算 ——
// 界面上没有这份数据(它只知道章号和偏移),重投一遍就成了「以第 0 章为准」。
WeReadClient::ProgressSyncInput g_last_sync_input;
bool g_has_sync_input = false;

void post(std::function<void()> fn) { app_post(std::move(fn)); }

void publish_phase(Phase phase, std::string message = {}) {
    post([phase, message] {
        g_phase = phase;
        g_message = message;
        app_invalidate();
    });
}

std::string str_of(const char* text, std::size_t cap) {
    if(!text) return {};
    return std::string(text, ::strnlen(text, cap));
}

std::string real_path(const char* path) { return Storage.resolve(path ? std::string(path) : std::string()); }

// 详情页那张封面该读哪个文件。上游的 cover.v2.bmp 是给墨水屏准备的缩略图,本机
// 的 BitmapConvertPassThrough 让转换器原样拷贝 —— 于是那个 .bmp 里装的其实是
// JPEG/PNG 字节。LVGL 认图是看扩展名的(.jpg/.jpeg 走 tjpgd、.png 走 lodepng,
// 没有 bmp 解码器),顶着 .bmp 的名字一个像素都解不出来。上游会把原始图一并留在
// cover.source.jpg / .png 上,扩展名是真的,直接读它。
std::string cover_file(const std::string& book_dir) {
    for(const char* name : {"/cover.source.jpg", "/cover.source.png"}) {
        const std::string path = book_dir + name;
        if(Storage.exists(path.c_str())) return real_path(path.c_str());
    }
    return {};
}

// ---------------------------------------------------------------------------
// 书架
// ---------------------------------------------------------------------------

std::vector<ShelfItem> read_shelf_items() {
    std::vector<ShelfItem> out;
    HalFile file;
    uint32_t count = 0;
    if(!WeReadStore::openShelf(file, count)) return out;
    out.reserve(count);
    for(uint32_t i = 0; i < count; ++i) {
        WeReadStore::ShelfRecord record;
        if(!WeReadStore::readShelfRecord(file, i, record)) break;
        ShelfItem item;
        item.title = str_of(record.title, sizeof(record.title));
        item.author = str_of(record.author, sizeof(record.author));
        item.downloaded = Storage.exists(WeReadStore::finalBookPath(record).c_str());
        out.push_back(std::move(item));
    }
    file.close();
    return out;
}

bool load_shelf_record(std::size_t index, WeReadStore::ShelfRecord& record) {
    HalFile file;
    uint32_t count = 0;
    if(!WeReadStore::openShelf(file, count)) return false;
    const bool ok = index < count && WeReadStore::readShelfRecord(file, static_cast<uint32_t>(index), record);
    file.close();
    return ok;
}

void publish_shelf(Phase phase, std::string message) {
    std::vector<ShelfItem> items = read_shelf_items();
    post([items = std::move(items), phase, message] {
        g_shelf = items;
        g_phase = phase;
        g_message = message;
        g_qr.clear();
        g_progress_pct = -1;
        app_invalidate();
    });
}

// ---------------------------------------------------------------------------
// 详情
// ---------------------------------------------------------------------------

void publish_detail(const WeReadStore::ShelfRecord& book, bool from_network, std::string working_note) {
    const std::string book_dir = WeReadStore::bookDirectory(book.bookId);
    const std::string epub = WeReadStore::finalBookPath(book);
    const bool on_device = Storage.exists(epub.c_str());

    std::string title = str_of(book.title, sizeof(book.title));
    std::string author = str_of(book.author, sizeof(book.author));
    std::string intro;
    int rating = 0, rating_count = 0;

    WeReadStore::BookDetailHeader header;
    HalFile detail;
    if(WeReadStore::openBookDetail(book_dir, header, detail)) {
        if(header.title[0]) title = str_of(header.title, sizeof(header.title));
        if(header.author[0]) author = str_of(header.author, sizeof(header.author));
        rating = header.newRating;
        rating_count = static_cast<int>(header.newRatingCount);
        if(header.introLength > 0) {
            std::string buffer(header.introLength, '\0');
            const int got = detail.read(buffer.data(), buffer.size());
            if(got > 0) intro.assign(buffer.data(), static_cast<std::size_t>(got));
        }
        detail.close();
    }
    const std::string cover = cover_file(book_dir);

    post([title, author, intro, cover, on_device, rating, rating_count, from_network, working_note] {
        g_title = title;
        g_author = author;
        g_intro = intro;
        g_cover_path = cover;
        g_on_device = on_device;
        g_rating = rating;
        g_rating_count = rating_count;
        if(from_network) {
            g_phase = Phase::Detail;
            g_message = working_note;
        }
        app_invalidate();
    });
}

// ---------------------------------------------------------------------------
// 章节列表 / 下载进度
// ---------------------------------------------------------------------------

void publish_chapters(const WeReadStore::ShelfRecord& book) {
    const std::string book_dir = WeReadStore::bookDirectory(book.bookId);
    const std::string toc = WeReadStore::tocPath(book.bookId);

    std::vector<ChapterItem> items;
    HalFile file;
    uint32_t count = 0;
    if(WeReadStore::openToc(toc, file, count)) {
        items.reserve(count);
        for(uint32_t i = 0; i < count; ++i) {
            WeReadStore::TocRecord record;
            if(!WeReadStore::readTocRecord(file, i, record)) break;
            ChapterItem item;
            item.title = str_of(record.title, sizeof(record.title));
            item.index = record.chapterIdx;
            item.words = record.wordCount;
            item.on_device = Storage.exists(WeReadStore::chapterPath(book_dir, i).c_str());
            items.push_back(std::move(item));
        }
        file.close();
    }
    post([items = std::move(items)] {
        g_chapters = items;
        g_phase = Phase::Chapters;
        g_progress_pct = -1;
        g_progress_text.clear();
        g_message = items.empty() ? "这本书没有章节列表" : "选第一章,再选最后一章";
        app_invalidate();
    });
}

const char* stage_label(WeReadClient::Operation::ProgressStage stage) {
    switch(stage) {
    case WeReadClient::Operation::ProgressStage::Chapters: return "下载章节";
    case WeReadClient::Operation::ProgressStage::Preparing: return "准备中";
    case WeReadClient::Operation::ProgressStage::Images: return "下载插图";
    case WeReadClient::Operation::ProgressStage::Packaging: return "打包";
    }
    return "";
}

// 每个阶段内部都有自己的 done/total,所以除了数值还要看阶段换没换 —— 换了就得重投
// 一次,哪怕 done 正好还是 0。
struct ProgressMark {
    WeReadClient::Operation::ProgressStage stage = WeReadClient::Operation::ProgressStage::Chapters;
    uint32_t done = 0;
    uint32_t total = 0;
    bool valid = false;
};
ProgressMark g_last_progress;

void publish_progress() {
    const auto stage = g_op->progressStage();
    const uint32_t done = g_op->progressCompleted();
    const uint32_t total = g_op->progressTotal();
    if(g_last_progress.valid && g_last_progress.stage == stage && g_last_progress.done == done &&
       g_last_progress.total == total)
        return;
    g_last_progress = {stage, done, total, true};

    const int percent = total ? static_cast<int>(static_cast<uint64_t>(done) * 100 / total) : -1;
    char text[96];
    ::snprintf(text, sizeof(text), "%s %u/%u", stage_label(stage), static_cast<unsigned>(done),
               static_cast<unsigned>(total));
    const std::string line(text);

    post([percent, line] {
        g_progress_pct = percent;
        g_progress_text = line;
        app_invalidate();
    });
}

void reset_progress() {
    g_last_progress = {};
    post([] {
        g_progress_pct = -1;
        g_progress_text.clear();
    });
}

// ---------------------------------------------------------------------------
// 划线 / 书评(读的是 Browse 作业落下的本地缓存,不联网)
// ---------------------------------------------------------------------------

std::string read_text_blob(HalFile& text, const WeReadBrowse::Record& record) {
    if(record.textLength == 0) return {};
    if(!text.seekSet(record.textOffset)) return {};
    std::string out(record.textLength, '\0');
    const int got = text.read(out.data(), out.size());
    if(got <= 0) return {};
    out.resize(static_cast<std::size_t>(got));
    return out;
}

void publish_browse(const char* bookId, int kind_filter) {
    WeReadStore::Session session;
    WeReadStore::loadSession(session);

    std::vector<BrowseItem> items;
    bool limited = false;

    WeReadBrowse::CacheManifest manifest;
    if(WeReadBrowse::loadCache(bookId, session.vid, manifest)) {
        const auto kind = static_cast<WeReadBrowse::Kind>(kind_filter);
        limited = (manifest.flags & WeReadBrowse::kCacheReviewsLimited) != 0;
        const uint32_t pages = manifest.pageCounts[WeReadBrowse::kindIndex(kind)];
        for(uint32_t page = 0; page < pages; ++page) {
            WeReadBrowse::PageHeader header;
            HalFile index;
            HalFile text;
            if(!WeReadBrowse::openPage(bookId, manifest, kind, page, header, index, text)) break;
            for(uint32_t i = 0; i < header.count; ++i) {
                WeReadBrowse::Record record;
                if(!WeReadBrowse::readRecord(index, header, i, record)) break;
                BrowseItem item;
                item.text = read_text_blob(text, record);
                item.chapter = str_of(record.chapter, sizeof(record.chapter));
                item.author = str_of(record.author, sizeof(record.author));
                item.heat = record.heat;
                item.rating = record.rating;
                items.push_back(std::move(item));
            }
            index.close();
            text.close();
        }
    }

    post([items = std::move(items), limited, kind_filter] {
        g_browse = items;
        g_browse_limited = limited;
        g_browse_kind = kind_filter;
        g_phase = Phase::Browse;
        // 「空」这一屏由界面自己说(它才知道当前是哪一类;书评那一类的空话不能
        // 写成「还没有划线」),这里别再叠一句上去。
        g_message.clear();
        app_invalidate();
    });
}

// ---------------------------------------------------------------------------
// 进度同步
// ---------------------------------------------------------------------------

const char* outcome_label(WeReadClient::ProgressSyncOutcome outcome) {
    switch(outcome) {
    case WeReadClient::ProgressSyncOutcome::Pending: return "还没有结果";
    case WeReadClient::ProgressSyncOutcome::AlreadySynced: return "两边一致,不用动";
    case WeReadClient::ProgressSyncOutcome::SelectionRequired: return "";
    case WeReadClient::ProgressSyncOutcome::ApplyRemote: return "已采用云端进度";
    case WeReadClient::ProgressSyncOutcome::LocalUploaded: return "已把本地进度传上去";
    }
    return "";
}

// ---------------------------------------------------------------------------
// op 的驱动
// ---------------------------------------------------------------------------

// 驱动当前 op 直到它报一个终态事件(或者按 park_range 停在选范围那一步)。
// working 是这个作业正常时的界面阶段 —— 登录打岔(QrReady)之后要回到它。
WeReadClient::Operation::Event pump(Phase working, bool park_range, bool is_download) {
    for(;;) {
        if(g_cancel_requested.exchange(false)) g_op->cancel();
        const auto event = g_op->step();
        if(is_download) publish_progress();

        switch(event) {
        case WeReadClient::Operation::Event::None:
            // 上游在等轮询间隔或者重试退避,睡一小会儿再来;它自己会用 nextActionAt_
            // 卡时间,这里问勤一点没关系。
            ::usleep(120 * 1000);
            break;
        case WeReadClient::Operation::Event::QrReady: {
            const std::string url = str_of(g_op->qrUrl(), 512);
            post([url] {
                g_qr = url;
                g_phase = Phase::Login;
                g_message = "用微信扫一下这个码";
                app_invalidate();
            });
            break;
        }
        case WeReadClient::Operation::Event::Authenticated:
            publish_phase(working, "登录好了");
            break;
        case WeReadClient::Operation::Event::ChapterRangeReady:
            if(park_range) return event;
            break;
        case WeReadClient::Operation::Event::Complete:
        case WeReadClient::Operation::Event::Cancelled:
        case WeReadClient::Operation::Event::Failed:
            return event;
        default:
            break;
        }
    }
}

// 取消/出错之后该回哪一屏。选过书就回详情,否则回书架 —— 不能停在「正在下载」
// 那种中间态上,界面会一直转圈。
void back_after_stop() {
    if(g_has_current_book) publish_detail(g_current_book, true, {});
    else publish_phase(Phase::Shelf, {});
}

// 真出错/被取消时把话说清楚,返回 true 表示这条命令到此为止。
bool fail_if_error(WeReadClient::Operation::Event event) {
    if(event != WeReadClient::Operation::Event::Failed &&
       event != WeReadClient::Operation::Event::Cancelled)
        return false;
    if(event == WeReadClient::Operation::Event::Cancelled) {
        back_after_stop();
        return true;
    }
    std::string text;
    switch(g_op->error()) {
    case WeReadClient::Error::Network: text = "网络不通,稍后再试"; break;
    case WeReadClient::Error::SessionExpired: text = "登录过期了,要重新扫码"; break;
    case WeReadClient::Error::LoginFailed: text = "登录没成,重新扫码试试"; break;
    case WeReadClient::Error::SdCard: text = "写存储失败,看看空间够不够"; break;
    default: text = "微信读书那边没成,稍后再试"; break;
    }
    publish_phase(Phase::Error, text);
    return true;
}

// ---------------------------------------------------------------------------
// 各个命令
// ---------------------------------------------------------------------------

void run_sync(bool with_covers) {
    if(!WeReadStore::hasAcceptedDisclaimer()) {
        publish_phase(Phase::Disclaimer);
        return;
    }
    reset_progress();
    if(!g_op) g_op = std::make_unique<WeReadClient::Operation>();
    const auto scope = with_covers ? WeReadClient::Operation::ShelfCoverScope::All
                                   : WeReadClient::Operation::ShelfCoverScope::None;
    if(!g_op->begin(WeReadClient::Operation::Kind::Sync, nullptr, {}, scope)) {
        publish_phase(Phase::Error, "书架同步起不来");
        return;
    }
    const auto event = pump(Phase::Shelf, false, with_covers);
    if(event == WeReadClient::Operation::Event::Complete) {
        publish_shelf(Phase::Shelf, {});
        return;
    }
    fail_if_error(event);
}

void open_detail(std::size_t index) {
    WeReadStore::ShelfRecord book;
    if(!load_shelf_record(index, book)) {
        publish_phase(Phase::Error, "本地书架里没有这一本");
        return;
    }
    g_current_book = book;
    g_has_current_book = true;
    // 先把缓存的那份垫上,界面上马上有东西看,不干等网络。
    publish_detail(book, false, {});
    publish_phase(Phase::Detail, "正在取详情…");

    if(!g_op) g_op = std::make_unique<WeReadClient::Operation>();
    if(!g_op->begin(WeReadClient::Operation::Kind::Detail, &book)) {
        publish_phase(Phase::Detail, {});
        return;
    }
    const auto event = pump(Phase::Detail, false, false);
    if(event == WeReadClient::Operation::Event::Complete ||
       event == WeReadClient::Operation::Event::DetailReady) {
        publish_detail(book, true, {});
        return;
    }
    if(fail_if_error(event)) return;
    // 拉详情没成不算致命:书架记录里的书名作者还在,只是没封面和简介。
    publish_detail(book, true, "详情没拉到,用的是本地缓存");
}

void publish_download_done(const WeReadStore::ShelfRecord& book) {
    const std::string path = real_path(WeReadStore::finalBookPath(book).c_str());
    std::vector<ShelfItem> items = read_shelf_items();
    post([items = std::move(items), path] {
        g_shelf = items;
        g_book_path = path;
        g_on_device = true;
        g_phase = Phase::Detail;
        g_message = "下好了,可以开始读了";
        g_progress_pct = -1;
        g_progress_text.clear();
        app_invalidate();
    });
}

void start_download(bool whole_book) {
    if(!g_has_current_book) {
        publish_phase(Phase::Error, "还没选书");
        return;
    }
    reset_progress();
    if(!g_op) g_op = std::make_unique<WeReadClient::Operation>();
    WeReadClient::DownloadOptions options;
    options.imagePolicy = WeReadStore::ImagePolicy::Embed;
    options.chapterScope = whole_book ? WeReadClient::DownloadOptions::ChapterScope::WholeBook
                                      : WeReadClient::DownloadOptions::ChapterScope::SelectRange;
    if(!g_op->begin(WeReadClient::Operation::Kind::Download, &g_current_book, options)) {
        publish_phase(Phase::Error, "下载起不来");
        return;
    }
    publish_phase(Phase::Download, {});

    const auto event = pump(Phase::Download, !whole_book, true);
    if(event == WeReadClient::Operation::Event::ChapterRangeReady) {
        g_parked = true;
        publish_chapters(g_current_book);
        return;
    }
    if(event == WeReadClient::Operation::Event::Complete) {
        publish_download_done(g_current_book);
        return;
    }
    fail_if_error(event);
}

void finish_download() {
    g_parked = false;
    publish_phase(Phase::Download, {});
    const auto event = pump(Phase::Download, false, true);
    if(event == WeReadClient::Operation::Event::Complete) {
        publish_download_done(g_current_book);
        return;
    }
    fail_if_error(event);
}

void run_browse(int kind) {
    if(!g_has_current_book) {
        publish_phase(Phase::Error, "还没选书");
        return;
    }
    if(!g_op) g_op = std::make_unique<WeReadClient::Operation>();
    const WeReadStore::BookRecord book = WeReadStore::bookRecord(g_current_book);
    if(!g_op->beginBrowseCache(book)) {
        publish_phase(Phase::Error, "拿不到划线");
        return;
    }
    post([kind] {
        g_browse_kind = -1;  // 还没装好
        g_phase = Phase::Browse;
        g_message = "正在取…";
        app_invalidate();
    });
    const auto event = pump(Phase::Browse, false, false);
    if(event == WeReadClient::Operation::Event::Complete) {
        publish_browse(g_current_book.bookId, kind);
        return;
    }
    fail_if_error(event);
}

void run_progress_sync(uint32_t toc_index, uint32_t char_offset, float local, bool resolve_mode, bool upload_local) {
    if(!g_has_current_book) {
        publish_phase(Phase::Error, "还没选书");
        return;
    }
    // 选方向那一步重算的是同一个位置,用 Compare 存下来的那份。
    if(resolve_mode && g_has_sync_input) {
        toc_index = g_last_sync_input.localTocIndex;
        char_offset = g_last_sync_input.localOffset;
        local = g_last_sync_input.localFraction;
    }
    const std::string epub =
        real_path(WeReadStore::finalBookPath(g_current_book).c_str());
    if(!Storage.exists(epub.c_str())) {
        publish_phase(Phase::Detail, "先下载到本地才能对进度");
        return;
    }

    float fraction = local;
    if(fraction < 0.0f) {
        // 界面不知道全书比例(书没在阅读页里开着),只知道章号和章内偏移 —— 用
        // 本地 EPUB 的目录换算一下。
        WeReadStore::TocRecord record;
        HalFile toc;
        uint32_t count = 0;
        if(WeReadStore::openToc(WeReadStore::tocPath(g_current_book.bookId), toc, count) && toc_index < count &&
           WeReadStore::readTocRecord(toc, toc_index, record)) {
            WeReadStore::mapChapterToFraction(epub, record.chapterUid, char_offset, fraction);
        }
        if(toc.isOpen()) toc.close();
    }

    WeReadClient::ProgressSyncInput input;
    input.localFraction = fraction;
    input.localTocIndex = toc_index;
    input.localOffset = char_offset;
    input.localOffsetBasis = WeReadClient::LocalOffsetBasis::VisibleText;
    g_last_sync_input = input;
    g_has_sync_input = true;

    const auto mode = resolve_mode ? (upload_local ? WeReadClient::ProgressSyncMode::UploadLocal
                                                   : WeReadClient::ProgressSyncMode::ApplyRemote)
                                   : WeReadClient::ProgressSyncMode::Compare;

    if(!g_op) g_op = std::make_unique<WeReadClient::Operation>();
    if(!g_op->beginProgressSync(g_current_book.bookId, input, mode)) {
        publish_phase(Phase::Error, "进度同步起不来");
        return;
    }
    publish_phase(Phase::Detail, "正在对进度…");
    const auto event = pump(Phase::Detail, false, false);
    if(fail_if_error(event)) return;

    const auto result = g_op->progressSyncResult();
    if(result.outcome == WeReadClient::ProgressSyncOutcome::SelectionRequired) {
        char text[192];
        ::snprintf(text, sizeof(text), "云端读到 %.1f%%,本地读到 %.1f%%\n以哪边为准?", result.remote.percent,
                   static_cast<double>(fraction) * 100.0);
        const std::string line(text);
        post([line] {
            g_sync_text = line;
            g_phase = Phase::SyncChoice;
            app_invalidate();
        });
        return;
    }

    // ApplyRemote:把云端的章 + 偏移换算成本地 EPUB 里的位置,让界面翻过去。
    std::string line = outcome_label(result.outcome);
    if(result.outcome == WeReadClient::ProgressSyncOutcome::ApplyRemote) {
        uint32_t jump_index = 0;
        float chapter_fraction = 0.0f;
        float book_fraction = 0.0f;
        if(WeReadStore::mapChapterToPosition(epub, result.remote.chapterUid, result.remote.chapterOffset, jump_index,
                                             chapter_fraction, book_fraction)) {
            char text[96];
            ::snprintf(text, sizeof(text), "已按云端进度跳到第 %u 章", static_cast<unsigned>(jump_index) + 1);
            line = text;
            const int pending = static_cast<int>(jump_index);
            post([pending] {
                g_pending_jump = pending;
                app_invalidate();
            });
        }
    }
    post([line] {
        g_sync_text = line;
        g_phase = Phase::Detail;
        g_message = line;
        app_invalidate();
    });
}

void handle(Command& cmd) {
    switch(cmd.kind) {
    case Command::Kind::Shutdown:
        break;
    case Command::Kind::Disclaimer:
        if(WeReadStore::acceptDisclaimer()) run_sync(false);
        else publish_phase(Phase::Error, "免责声明存不下来");
        break;
    case Command::Kind::SyncShelf:
        run_sync(cmd.flag);
        break;
    case Command::Kind::Logout:
        WeReadStore::clearSession();
        WeReadStore::clearShelf();
        WeReadBrowse::clearAllCaches();
        if(g_op) g_op->reset();
        g_has_current_book = false;
        post([] {
            g_shelf.clear();
            g_chapters.clear();
            g_browse.clear();
            g_qr.clear();
            g_phase = Phase::Idle;
            g_message = "已经退出登录";
            app_invalidate();
        });
        break;
    case Command::Kind::LoadShelf: {
        std::vector<ShelfItem> items = read_shelf_items();
        post([items = std::move(items)] {
            g_shelf = std::move(items);
            g_phase = g_shelf.empty() ? Phase::Idle : Phase::Shelf;
            app_invalidate();
        });
        break;
    }
    case Command::Kind::Detail:
        open_detail(cmd.index);
        break;
    case Command::Kind::RefreshDetail:
        if(g_has_current_book) publish_detail(g_current_book, true, {});
        else publish_phase(Phase::Shelf, {});
        break;
    case Command::Kind::Download:
        start_download(cmd.flag);
        break;
    case Command::Kind::Range:
        if(g_parked && g_op && g_op->setChapterRange(cmd.first, cmd.last)) finish_download();
        else {
            g_parked = false;
            publish_phase(Phase::Error, "这个范围选不了");
        }
        break;
    case Command::Kind::Cancel:
        // op 停在选章节范围那一步时 pump 早就返回了,得在这里把它收拾掉。
        g_cancel_requested.store(false);
        if(g_parked) {
            g_parked = false;
            if(g_op) {
                g_op->cancel();
                pump(Phase::Detail, false, false);
                g_op->reset();
            }
        }
        // 跑着的 op 由 pump 里的 cancel 分支收场(见 fail_if_error);这条命令走到
        // 这里的时候它已经落定了。两处都归到同一个地方,是为了保证界面不会停在
        // 中间态上。
        back_after_stop();
        break;
    case Command::Kind::Browse:
        run_browse(static_cast<int>(cmd.index));
        break;
    case Command::Kind::SyncProgress:
        run_progress_sync(cmd.toc_index, cmd.char_offset, cmd.fraction, false, false);
        break;
    case Command::Kind::SyncResolve:
        run_progress_sync(cmd.toc_index, cmd.char_offset, cmd.fraction, true, cmd.flag);
        break;
    }
}

void worker_main() {
    for(;;) {
        Command cmd;
        {
            std::unique_lock<std::mutex> lock(g_mutex);
            g_cv.wait(lock, [] { return !g_queue.empty() || !g_running; });
            if(!g_running && g_queue.empty()) return;
            cmd = std::move(g_queue.front());
            g_queue.pop_front();
        }
        if(cmd.kind == Command::Kind::Shutdown) return;
        handle(cmd);
    }
}

}  // namespace

// ===========================================================================
// 对外接口
// ===========================================================================

void start() {
    if(g_thread.joinable()) return;
    // /.crosspoint/... 那套固件绝对路径映射到 app 自己的数据目录。
    Storage.setDataDir(g_settings.data_dir());
    WeReadStore::ensureRoot();
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_running = true;
    }
    g_thread = std::thread(worker_main);
}

void stop() {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if(!g_running) return;
        g_queue.push_back(Command{Command::Kind::Shutdown});
        g_running = false;
    }
    g_cv.notify_all();
    if(g_thread.joinable()) g_thread.join();
}

void accept_disclaimer() { enqueue(Command{Command::Kind::Disclaimer}); }

void sync_shelf(bool with_covers) {
    Command cmd{Command::Kind::SyncShelf};
    cmd.flag = with_covers;
    enqueue(std::move(cmd));
}

void logout() { enqueue(Command{Command::Kind::Logout}); }

void load_shelf_from_disk() { enqueue(Command{Command::Kind::LoadShelf}); }

void open_detail(std::size_t shelf_index) {
    Command cmd{Command::Kind::Detail};
    cmd.index = shelf_index;
    enqueue(std::move(cmd));
}

void refresh_detail() { enqueue(Command{Command::Kind::RefreshDetail}); }

void begin_download(bool whole_book) {
    Command cmd{Command::Kind::Download};
    cmd.flag = whole_book;
    enqueue(std::move(cmd));
}

void set_chapter_range(uint32_t first, uint32_t last) {
    Command cmd{Command::Kind::Range};
    cmd.first = first;
    cmd.last = last;
    enqueue(std::move(cmd));
}

void cancel() {
    g_cancel_requested.store(true);
    enqueue(Command{Command::Kind::Cancel});
}

void load_browse(int kind) {
    Command cmd{Command::Kind::Browse};
    cmd.index = static_cast<std::size_t>(kind);
    enqueue(std::move(cmd));
}

void sync_progress(float fraction, uint32_t toc_index, uint32_t char_offset) {
    Command cmd{Command::Kind::SyncProgress};
    cmd.fraction = fraction;
    cmd.toc_index = toc_index;
    cmd.char_offset = char_offset;
    enqueue(std::move(cmd));
}

void resolve_sync(bool upload_local) {
    Command cmd{Command::Kind::SyncResolve};
    cmd.flag = upload_local;
    enqueue(std::move(cmd));
}

int take_pending_jump() {
    const int jump = g_pending_jump;
    g_pending_jump = -1;
    return jump;
}

Phase phase() { return g_phase; }
const std::string& message() { return g_message; }
const std::string& qr_url() { return g_qr; }
int progress_percent() { return g_progress_pct; }
const std::string& progress_text() { return g_progress_text; }
const std::vector<ShelfItem>& shelf() { return g_shelf; }
const std::vector<ChapterItem>& chapters() { return g_chapters; }
const std::vector<BrowseItem>& browse() { return g_browse; }
bool browse_limited() { return g_browse_limited; }
int browse_kind() { return g_browse_kind; }
const std::string& book_title() { return g_title; }
const std::string& book_author() { return g_author; }
const std::string& book_intro() { return g_intro; }
const std::string& book_cover_path() { return g_cover_path; }
const std::string& book_path() { return g_book_path; }
bool book_on_device() { return g_on_device; }
int book_rating() { return g_rating; }
int book_rating_count() { return g_rating_count; }
const std::string& sync_text() { return g_sync_text; }

}  // namespace weread_service
