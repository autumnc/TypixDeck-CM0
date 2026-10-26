#include "flomo_db.h"

#include "flomo_api.h"   // memo_from_json / html_to_text
#include "json_parser.h"
#include "safe_file.h"   // pjournal src 的版本:safe_write_file 是原子写 + fsync
#include "settings.h"    // home_dir()

#include <string>

namespace {

std::string db_path() {
    return flomo_db_dir() + "/memos.json";
}

}  // namespace

std::string flomo_db_dir() {
    return home_dir() + "/.flomo-typix";
}

bool flomo_db_load(Store &store) {
    ensure_dir_path(flomo_db_dir());
    const std::string raw = read_whole_file(db_path());
    if(raw.empty()) return true;   // 还没有库文件,当成空库
    JsonValue root = JsonValue::parse(raw);
    if(!root.isObject()) return true;
    store.token = root["token"].asString();
    store.lastSync = root["last_sync"].asString();
    const JsonValue &arr = root["memos"];
    if(arr.isArray()) {
        for(size_t i = 0; i < arr.size(); ++i) {
            Memo m = memo_from_json(arr[i]);
            // content_text 存的是本地编辑用的纯文本;远端返回的 HTML 还原结果可能和它
            // 不一致(比如用户手改过),以本地存的为准。
            m.contentText = arr[i]["content_text"].asString(m.contentText);
            m.dirty = arr[i]["dirty"].asBool(false);
            m.pendingOp = arr[i]["pending_op"].asString();
            store.memos.push_back(m);
        }
    }
    sort_memos(store.memos);
    return true;
}

bool flomo_db_save(const Store &store) {
    ensure_dir_path(flomo_db_dir());
    JsonValue root = JsonValue::object();
    root.set("token", JsonValue(store.token));
    root.set("last_sync", JsonValue(store.lastSync));
    JsonValue arr = JsonValue::array();
    for(const auto &m : store.memos) {
        JsonValue v = JsonValue::object();
        v.set("slug", JsonValue(m.slug));
        v.set("content", JsonValue(m.contentHtml));
        v.set("content_text", JsonValue(m.contentText));
        v.set("created_at", JsonValue(m.createdAt));
        v.set("updated_at", JsonValue(m.updatedAt));
        v.set("deleted_at", m.deleted ? JsonValue("1") : JsonValue(nullptr));
        v.set("dirty", JsonValue(m.dirty));
        v.set("pending_op", JsonValue(m.pendingOp));
        JsonValue tags = JsonValue::array();
        for(const auto &t : m.tags) tags.pushBack(JsonValue(t));
        v.set("tags", tags);
        arr.pushBack(v);
    }
    root.set("memos", arr);
    return safe_write_file(db_path(), root.serialize());
}
