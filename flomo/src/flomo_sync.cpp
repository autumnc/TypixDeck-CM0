// 同步流程逐字移植自原 C1ancher/Flomo 的 main.cpp syncStore(),只是把 AppState 那部分
// 剥掉了:这里只负责算出一份新的 Store,界面重绘由 flomo_ui.cpp 拿到结果之后自己做。
#include "flomo_sync.h"

#include "flomo_api.h"

#include <algorithm>
#include <mutex>
#include <thread>
#include <utility>

namespace {

std::mutex g_mu;
bool g_busy = false;
bool g_has_result = false;
Store g_result_store;
std::string g_result_status;

// 一条笔记的改动全部推完之后,远端返回的 memo 会带真正的时间戳和 slug;把它并回本地。
// 返回 false 表示「这次同步该中止了」。
void sync_store(Store &store, std::string &status) {
    if(store.token.empty()) {
        status = "未登录 · L 键登录";
        return;
    }
    FlomoApi api(store.token);

    // 1) 推本地改动。任何一条失败就整体中止 —— 已经推成功的那些保留在 store 里,
    //    交回界面后照样落盘,用户改天再按 R 重试剩下的。
    for(auto &m : store.memos) {
        if(!m.dirty) continue;
        ApiResult r;
        std::string op_name;
        if(m.pendingOp == "create") {
            r = api.create_memo(m.contentText);
            op_name = "创建";
        } else if(m.pendingOp == "update") {
            r = api.update_memo(m.slug, m.contentText);
            op_name = "编辑";
        } else if(m.pendingOp == "delete") {
            // 本地新建、还没拿到远端 slug 的,删了就是删了,不用惊动服务器
            if(isLocalOnly(m)) {
                m.dirty = false;
                m.pendingOp.clear();
                continue;
            }
            r = api.delete_memo(m.slug);
            op_name = "删除";
            // 服务端已经删掉(或本来就不存在)时返回「没有找到 memo」,本地当作删除成功,
            // 否则这条 dirty 永远清不掉,每次同步都卡在这里。
            if(!r.ok && r.message.find("没有找到") != std::string::npos) {
                m.dirty = false;
                m.pendingOp.clear();
                continue;
            }
        } else {
            continue;
        }
        if(!r.ok) {
            status = op_name + "失败: " + r.message;
            return;
        }

        if(m.pendingOp == "create") {
            Memo remote = FlomoApi::memo_from_result(r);
            if(remote.slug.empty()) {
                m.dirty = false;
                m.pendingOp.clear();
                status = "创建已提交,但响应里没有 slug";
                return;
            }
            m = remote;
        } else if(m.pendingOp == "update") {
            Memo remote = FlomoApi::memo_from_result(r);
            if(!remote.slug.empty()) m = remote;
            else {
                m.dirty = false;
                m.pendingOp.clear();
            }
        } else {
            m.dirty = false;
            m.pendingOp.clear();
        }
    }

    // 2) 已经确认删掉、也没有别的本地改动的,从本地库里真正去掉
    store.memos.erase(
        std::remove_if(store.memos.begin(), store.memos.end(),
                       [](const Memo &m) { return m.deleted && !m.dirty; }),
        store.memos.end());

    // 3) 分页拉远端最新。limit=200,按 updated_at 倒序,直到某页不满 200 为止。
    std::string slug, updated;
    for(int page = 0; page < 30; ++page) {
        ApiResult r = api.list_page(slug, updated);
        if(!r.ok) {
            status = "刷新失败: " + r.message;
            return;
        }
        if(!r.data.isArray() || r.data.size() == 0) break;
        for(size_t i = 0; i < r.data.size(); ++i) {
            Memo m = memo_from_json(r.data[i]);
            if(m.deleted) remove_memo_by_slug(store.memos, m.slug);
            else upsert_memo(store.memos, m);
            slug = m.slug;
            updated = m.updatedAt;
        }
        if(r.data.size() < 200) break;
    }

    store.lastSync = now_stamp();
    sort_memos(store.memos);
    int visible = 0;
    for(const auto &m : store.memos)
        if(!m.deleted) ++visible;
    status = "同步完成 " + std::to_string(visible) + " 条";
}

void worker(Store store) {
    std::string status;
    sync_store(store, status);
    // 结果发出去之后才放开 busy:主线程看到结果时,下一次同步一定可以安全开始。
    std::lock_guard<std::mutex> lk(g_mu);
    g_result_store = std::move(store);
    g_result_status = std::move(status);
    g_has_result = true;
    g_busy = false;
}

}  // namespace

bool sync_start(const Store &snapshot) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if(g_busy) return false;
        g_busy = true;
        g_has_result = false;
    }
    std::thread(worker, snapshot).detach();
    return true;
}

bool sync_busy() {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_busy;
}

bool sync_take(Store &out_store, std::string &out_status) {
    std::lock_guard<std::mutex> lk(g_mu);
    if(!g_has_result) return false;
    out_store = std::move(g_result_store);
    out_status = std::move(g_result_status);
    g_result_store = Store {};
    g_result_status.clear();
    g_has_result = false;
    return true;
}
