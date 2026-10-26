// MCP 工具集(第一批:**只读**)。
//
// 读的都是各 app 自己在用的数据文件 —— 只读所以不存在和正在跑的 app 抢写的问题。
// 路径和格式全部对着写它们的那份代码抄的,不是猜的:
//   任务   ~/.typix-gtd/gtd.json          —— GTD app 的整库(JSON)
//   浮墨   ~/.flomo-typix/memos.json      —— flomo_db.cpp 的落盘格式
//   阅读   ~/.typix-reader/reading_stats.txt —— stats_store.cpp 的文本格式(见下)
//   设置   ~/.pjournal-lvgl/settings/<键> —— 一个键一个文件,纯文本
//   app    ~/Apps                          —— 可执行文件,文件名就是显示名
//   文件   home 之下任意路径                —— files.list / files.read,见下面那节
#include "mcp.h"

#include "foreground.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

namespace va {
namespace mcp {
namespace {

// 自己读文件,不引 pjournal 的 src/safe_file.cpp —— 那份为了 report_edit_mode 把
// settings.cpp(home_dir)也拖了进来,而这个 daemon 是刻意只吃零依赖那几份源码的
// (见 CMakeLists 顶上那段)。这里的用法就是「整个读进来,读不到当空」,不需要它那套
// 原子写。
std::string read_file(const std::string &path) {
    std::string out;
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return out;
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    fclose(f);
    return out;
}

bool path_exists(const std::string &path) {
    struct stat st {};
    return stat(path.c_str(), &st) == 0;
}

std::string home() {
    const char *h = getenv("HOME");
    return (h && *h) ? std::string(h) : std::string("/home/ywz");
}

std::string trim(const std::string &s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return std::string();
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

// 按 n 截断,但**不切在 UTF-8 中间** —— 切出半个汉字的话小智那边收到的是乱码,
// 而这里的输出多半是给人念的中文。
std::string cut_utf8(const std::string &s, size_t n) {
    if (s.size() <= n) return s;
    size_t cut = n;
    while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80) cut--;
    return s.substr(0, cut);
}

std::string clip(const std::string &s, size_t n) {
    if (s.size() <= n) return s;
    return cut_utf8(s, n) + "…";
}

std::string one_line(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) out += (c == '\n' || c == '\r' || c == '\t') ? ' ' : c;
    return out;
}

void split_on(const std::string &s, char sep, std::vector<std::string> &out) {
    size_t pos = 0;
    while (pos <= s.size()) {
        size_t p = s.find(sep, pos);
        if (p == std::string::npos) {
            out.push_back(s.substr(pos));
            break;
        }
        out.push_back(s.substr(pos, p - pos));
        pos = p + 1;
    }
}

// ── device.status ───────────────────────────────────────────────────────────
ToolResult t_device_status(const JsonValue &) {
    ToolResult r;
    std::string out;

    // 电量。抄 launcher 状态栏那套:扫 /sys/class/power_supply,跳过 Mains/USB 那几条
    // (它们是「插着电」不是电池),优先取 type == Battery 的那条。
    const char *base = "/sys/class/power_supply";
    int pct = -1;
    std::string status;
    DIR *d = opendir(base);
    if (d) {
        while (dirent *e = readdir(d)) {
            const std::string name = e->d_name;
            if (name.empty() || name[0] == '.') continue;
            const std::string dir = std::string(base) + "/" + name;
            const std::string cap = trim(read_file(dir + "/capacity"));
            if (cap.empty()) continue;
            const std::string type = trim(read_file(dir + "/type"));
            if (type == "Mains" || type == "USB" || type == "USB_C") continue;
            pct = atoi(cap.c_str());
            status = trim(read_file(dir + "/status"));
            if (type == "Battery") break;
        }
        closedir(d);
    }
    if (pct >= 0) {
        out += "电量 " + std::to_string(pct) + "%";
        if (status == "Charging") out += "(正在充电)";
        else if (status == "Full") out += "(已充满)";
        else if (!status.empty()) out += "(" + status + ")";
        out += "\n";
    } else {
        out += "电量读不到\n";
    }

    time_t now = time(nullptr);
    tm lt {};
    localtime_r(&now, &lt);
    char buf[64];
    strftime(buf, sizeof buf, "%Y-%m-%d %H:%M", &lt);
    out += std::string("时间 ") + buf + "\n";

    const std::string fg = foreground_app();
    out += "前台在跑:" + (fg.empty() ? std::string("(没有 app,停在启动器)") : fg) + "\n";

    r.text = out;
    return r;
}

// ── apps.list ───────────────────────────────────────────────────────────────
ToolResult t_apps_list(const JsonValue &) {
    ToolResult r;
    const std::string dir = home() + "/Apps";
    DIR *d = opendir(dir.c_str());
    if (!d) {
        r.is_error = true;
        r.text = "打不开 " + dir;
        return r;
    }
    std::vector<std::string> names;
    while (dirent *e = readdir(d)) {
        const std::string n = e->d_name;
        if (n.empty() || n[0] == '.') continue;
        // 启动器自己不在网格上(它把自己 realpath 排除掉了),列出来只会让小智
        // 说得出一个界面上根本没有的名字。
        if (n == "launcher") continue;
        const std::string p = dir + "/" + n;
        struct stat st {};
        if (stat(p.c_str(), &st) != 0) continue;
        if (!S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode)) continue;
        if (access(p.c_str(), X_OK) != 0) continue;
        names.push_back(n);
    }
    closedir(d);
    std::sort(names.begin(), names.end());

    r.text = "共 " + std::to_string(names.size()) + " 个:";
    for (size_t i = 0; i < names.size(); i++) r.text += (i ? "、" : "") + names[i];
    r.text += "。启动器网格最后一格是「设置」。";
    return r;
}

// ── tasks.list ──────────────────────────────────────────────────────────────
ToolResult t_tasks_list(const JsonValue &args) {
    ToolResult r;
    const std::string path = home() + "/.typix-gtd/gtd.json";
    const std::string raw = read_file(path);
    if (raw.empty()) {
        r.is_error = true;
        r.text = "读不到 " + path;
        return r;
    }
    const JsonValue root = JsonValue::parse(raw);
    const JsonValue &tasks = root["tasks"];
    if (!tasks.isArray()) {
        r.is_error = true;
        r.text = "gtd.json 里没有 tasks 数组";
        return r;
    }
    const std::string want = trim(args["status"].asString());
    int limit = args["limit"].asInt(20);
    if (limit <= 0 || limit > 100) limit = 20;

    std::vector<std::string> lines;
    for (size_t i = 0; i < tasks.size(); i++) {
        const JsonValue &t = tasks[i];
        const std::string title = t["title"].asString();
        if (title.empty()) continue;
        const std::string status = t["status"].asString("todo");
        // 不给 status 时只报未完成的 —— 已完成的对「我现在要干什么」没意义。
        if (want.empty() ? status == "done" : status != want) continue;

        std::string line = "- ";
        const std::string pri = t["priority"].asString();
        if (!pri.empty()) line += "[" + pri + "] ";
        line += title;
        const std::string due = t["due"].asString();
        if (!due.empty()) line += "(截止 " + due + ")";
        const std::string proj = t["project"].asString();
        if (!proj.empty()) line += "(项目 " + proj + ")";
        lines.push_back(clip(line, 200));
        if ((int)lines.size() >= limit) break;
    }
    if (lines.empty()) {
        r.text = want.empty() ? "没有未完成的任务。" : "没有状态是 " + want + " 的任务。";
        return r;
    }
    r.text = "共 " + std::to_string(lines.size()) + " 条:\n";
    for (const std::string &l : lines) r.text += l + "\n";
    return r;
}

// ── notes.list ──────────────────────────────────────────────────────────────
ToolResult t_notes_list(const JsonValue &args) {
    ToolResult r;
    const std::string path = home() + "/.flomo-typix/memos.json";
    const std::string raw = read_file(path);
    if (raw.empty()) {
        r.text = "浮墨还没有本地笔记(或者一次都还没同步上)。";
        return r;
    }
    const JsonValue root = JsonValue::parse(raw);
    const JsonValue &memos = root["memos"];
    if (!memos.isArray()) {
        r.is_error = true;
        r.text = "memos.json 里没有 memos 数组";
        return r;
    }
    int limit = args["limit"].asInt(5);
    if (limit <= 0 || limit > 50) limit = 5;

    std::vector<std::pair<std::string, std::string>> items;  // (created_at, 正文)
    for (size_t i = 0; i < memos.size(); i++) {
        const JsonValue &m = memos[i];
        // 软删的记 deleted_at:"1";没删的是 null。别把删掉的报出来。
        if (!m["deleted_at"].isNull()) continue;
        std::string text = one_line(trim(m["content_text"].asString()));
        if (text.empty()) continue;
        items.push_back({m["created_at"].asString(), clip(text, 200)});
    }
    if (items.empty()) {
        r.text = "浮墨里还没有笔记。";
        return r;
    }
    // created_at 是 "2026-09-25 10:30:00" 这种,按字符串倒序就是时间倒序。
    std::sort(items.begin(), items.end(),
              [](const std::pair<std::string, std::string> &a,
                 const std::pair<std::string, std::string> &b) { return a.first > b.first; });

    r.text = "最近 " + std::to_string(std::min((size_t)limit, items.size())) + " 条笔记:\n";
    for (size_t i = 0; i < items.size() && i < (size_t)limit; i++)
        r.text += "- [" + items[i].first + "] " + items[i].second + "\n";
    return r;
}

// ── books.list ──────────────────────────────────────────────────────────────
// reading_stats.txt 的格式(stats_store.cpp 里写的):
//   lastclock <epoch>
//   session  <日序> <毫秒>
//   book <总时长> <次数> <上次时长> <首次> <最近> <读完于> <进度> <章进度> <读完> \t 路径 \t 标题 \t 作者
//   bday <日序> <毫秒>          ← 属于上面最近的一条 book
// 注意 TAB 只切在「最后一个数值」和「路径」之间:前半段是 book + 9 个数(空格分),
// 后半段才是 path/标题/作者(TAB 分)。
ToolResult t_books_list(const JsonValue &args) {
    ToolResult r;
    const std::string path = home() + "/.typix-reader/reading_stats.txt";
    const std::string raw = read_file(path);
    if (raw.empty()) {
        r.text = "阅读器还没有阅读记录。";
        return r;
    }
    struct Row {
        std::string title, author;
        long last = 0;
        int pct = 0;
        int finished = 0;
    };
    std::vector<Row> rows;
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t nl = raw.find('\n', pos);
        const std::string line =
            raw.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = (nl == std::string::npos) ? raw.size() : nl + 1;
        if (line.rfind("book ", 0) != 0) continue;
        const size_t tab = line.find('\t');
        if (tab == std::string::npos) continue;
        std::vector<std::string> f, t;
        split_on(line.substr(0, tab), ' ', f);
        split_on(line.substr(tab + 1), '\t', t);
        if (f.size() < 10 || t.size() < 3) continue;
        Row row;
        row.last = atol(f[5].c_str());   // book 之后第 5 个数 = 最近
        row.pct = atoi(f[7].c_str());    // 第 7 个 = 进度
        row.finished = atoi(f[9].c_str());
        row.title = trim(t[1]);
        row.author = trim(t[2]);
        if (row.title.empty()) continue;
        rows.push_back(row);
    }
    if (rows.empty()) {
        r.text = "阅读器还没有阅读记录。";
        return r;
    }
    std::sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) { return a.last > b.last; });

    int limit = args["limit"].asInt(10);
    if (limit <= 0 || limit > 50) limit = 10;
    r.text = "书架(按最近在读排序):\n";
    for (size_t i = 0; i < rows.size() && i < (size_t)limit; i++) {
        r.text += "- 《" + rows[i].title + "》";
        if (!rows[i].author.empty()) r.text += " " + rows[i].author;
        if (rows[i].finished) r.text += " [已读完]";
        else r.text += " 进度 " + std::to_string(rows[i].pct) + "%";
        r.text += "\n";
    }
    return r;
}

// ── settings.get ────────────────────────────────────────────────────────────
ToolResult t_settings_get(const JsonValue &args) {
    ToolResult r;
    const std::string dir = home() + "/.pjournal-lvgl/settings";
    const std::string key = trim(args["key"].asString());
    if (!key.empty()) {
        // 键名来自模型,拼路径前先挡掉路径穿越 —— 不然它能读走 ~/.ssh 之类的东西。
        if (key.find('/') != std::string::npos || key.find("..") != std::string::npos) {
            r.is_error = true;
            r.text = "键名不合法:" + key;
            return r;
        }
        const std::string v = trim(read_file(dir + "/" + key));
        if (v.empty() && !path_exists(dir + "/" + key)) {
            r.is_error = true;
            r.text = "没有这个设置项:" + key;
            return r;
        }
        r.text = key + " = " + clip(v, 200);
        return r;
    }

    DIR *d = opendir(dir.c_str());
    if (!d) {
        r.is_error = true;
        r.text = "打不开 " + dir;
        return r;
    }
    std::vector<std::string> keys;
    while (dirent *e = readdir(d)) {
        const std::string n = e->d_name;
        if (n.empty() || n[0] == '.') continue;
        keys.push_back(n);
    }
    closedir(d);
    std::sort(keys.begin(), keys.end());
    r.text = "设备设置(共 " + std::to_string(keys.size()) + " 项):\n";
    for (const std::string &k : keys)
        r.text += "- " + k + " = " + clip(trim(read_file(dir + "/" + k)), 80) + "\n";
    return r;
}

// ── files.list / files.read ─────────────────────────────────────────────────
// 通用文件访问:home 之下随便看。上面那几个工具只认死路径,「读一下我那个笔记文件」
// 它就答不上来,这两个是补那一块。两道闸:
//   1. **realpath 解析之后**必须落在 home 之内 —— 挡的是「home 里放个指向 /etc 的软链」
//      这种绕法;拿模型给的字符串做前缀匹配会被它整条绕过。
//   2. 屏蔽清单(kDeny)里的位置一律当不存在,读不了、列目录时也不列出来 —— 里面是
//      私钥、令牌、命令历史,小智会把读到的念出来,不该进云侧的上下文。
constexpr size_t kReadMax = 16 * 1024;    // files.read 一次最多回 16 KB
constexpr size_t kListShow = 100;         // files.list 一次最多列这么多项
constexpr size_t kListScan = 10000;       // 收这么多就够排序了,别把内存交给一个大目录

// 解析软链之后的 home。比前缀必须拿这个,不能拿 home() 的字面量。
const std::string &home_real() {
    static const std::string h = [] {
        char buf[PATH_MAX];
        return realpath(home().c_str(), buf) ? std::string(buf) : home();
    }();
    return h;
}

// 屏蔽清单,相对 home 的路径(文件或目录)。
// 匹配分两种:
//   - 带「/」的(如 .typix-voice/config)按层级匹配:精确相等或以它加「/」开头。
//   - 不带「/」的按 **home 之下第一个路径分量**的前缀匹配 —— 因为 .bash_history 在设备上
//     是几百个 `.bash_history-<pid>.tmp`,只认精确名等于一个都挡不住。
const char *const kDeny[] = {
    ".ssh",                  // 私钥,读出来就完了
    ".gnupg",
    ".claude",               // 会话记录,里面是整个项目的上下文
    ".typix-voice/config",   // mcp_url 里是小智的 JWT,还有百度 ASR 的 key
    ".bash_history",
    ".bash_profile",
    ".bashrc",
    ".profile",
};

bool path_denied(const std::string &abs) {
    const std::string &h = home_real();
    if (abs.size() <= h.size() + 1 || abs.compare(0, h.size(), h) != 0 || abs[h.size()] != '/')
        return false;   // home 本身或不在 home 之下
    const std::string rel = abs.substr(h.size() + 1);   // 不带前导「/」
    const size_t slash = rel.find('/');
    const std::string top = (slash == std::string::npos) ? rel : rel.substr(0, slash);

    for (const char *d : kDeny) {
        const std::string rule = d;
        if (rule.find('/') != std::string::npos) {
            if (rel == rule || rel.compare(0, rule.size() + 1, rule + "/") == 0) return true;
        } else if (top == rule || top.compare(0, rule.size(), rule) == 0) {
            return true;
        }
    }
    return false;
}

// 模型给的路径 → 本机绝对路径(已解析软链)。被拒时返回空串,err 里是能念给人听的原因。
std::string resolve_path(const std::string &raw, std::string &err) {
    const std::string &h = home_real();
    std::string p = trim(raw);
    if (p.empty() || p == "~") p = h;
    else if (p.rfind("~/", 0) == 0) p = h + p.substr(1);
    else if (p[0] != '/') p = h + "/" + p;   // 相对路径按 home 算

    char buf[PATH_MAX];
    if (!realpath(p.c_str(), buf)) {
        err = "找不到这个路径:" + p;
        return std::string();
    }
    const std::string abs = buf;
    const bool under_home =
        abs != h && abs.size() > h.size() && abs.compare(0, h.size(), h) == 0 && abs[h.size()] == '/';
    if (abs != h && !under_home) {
        err = "只能看 home 目录里的东西,看不了 " + abs;
        return std::string();
    }
    if (path_denied(abs)) {
        err = "这个位置不让读:" + abs.substr(h.size());
        return std::string();
    }
    return abs;
}

std::string human_size(long long n) {
    char buf[32];
    if (n < 1024) snprintf(buf, sizeof buf, "%lld B", n);
    else if (n < 1024 * 1024) snprintf(buf, sizeof buf, "%.1f KB", n / 1024.0);
    else snprintf(buf, sizeof buf, "%.1f MB", n / (1024.0 * 1024.0));
    return buf;
}

// 看着像二进制就当读不了 —— 硬塞给云侧一串 NUL 和控制字符,它只能回一句「读不懂」,
// 不如直接说清楚。判据:有 NUL 就是;否则控制字符超过一成也算。
bool looks_binary(const std::string &s) {
    size_t bad = 0;
    for (unsigned char c : s) {
        if (c == 0) return true;
        if ((c < 0x20 && c != '\t' && c != '\n' && c != '\r') || c == 0x7F) bad++;
    }
    return bad * 10 > s.size();
}

ToolResult t_files_list(const JsonValue &args) {
    ToolResult r;
    std::string err;
    const std::string abs = resolve_path(args["path"].asString(), err);
    if (abs.empty()) {
        r.is_error = true;
        r.text = err;
        return r;
    }
    struct stat st {};
    if (stat(abs.c_str(), &st) != 0) {
        r.is_error = true;
        r.text = "打不开 " + abs;
        return r;
    }
    if (!S_ISDIR(st.st_mode)) {
        r.is_error = true;
        r.text = abs + " 是个文件不是目录,要看内容用 files.read。";
        return r;
    }
    DIR *d = opendir(abs.c_str());
    if (!d) {
        r.is_error = true;
        r.text = "打不开 " + abs;
        return r;
    }
    struct Ent {
        std::string name;
        bool dir;
        long long size;
    };
    std::vector<Ent> es;
    size_t total = 0;
    size_t hidden = 0;
    while (dirent *e = readdir(d)) {
        const std::string n = e->d_name;
        if (n.empty() || n == "." || n == "..") continue;
        const std::string p = abs + "/" + n;
        if (path_denied(p)) {
            hidden++;   // 屏蔽的位置当它不存在
            continue;
        }
        struct stat s {};
        if (stat(p.c_str(), &s) != 0) continue;   // 断掉的软链之类,列出来只会让人去点
        total++;
        if (es.size() < kListScan) es.push_back({n, S_ISDIR(s.st_mode) != 0, (long long)s.st_size});
    }
    closedir(d);

    if (es.empty()) {
        r.text = hidden ? abs + " 里的东西不让看。" : abs + " 是空的。";
        return r;
    }
    std::sort(es.begin(), es.end(), [](const Ent &a, const Ent &b) {
        if (a.dir != b.dir) return a.dir;   // 目录排在前面
        return a.name < b.name;
    });
    const size_t show = std::min(es.size(), kListShow);
    r.text = abs + "(共 " + std::to_string(total) + " 项";
    if (total > show) r.text += ",只列前 " + std::to_string(show) + " 项";
    r.text += "):\n";
    for (size_t i = 0; i < show; i++) {
        r.text += "- " + es[i].name;
        r.text += es[i].dir ? "/" : ("  " + human_size(es[i].size));
        r.text += "\n";
    }
    return r;
}

ToolResult t_files_read(const JsonValue &args) {
    ToolResult r;
    const std::string raw = args["path"].asString();
    if (trim(raw).empty()) {
        r.is_error = true;
        r.text = "要读哪个文件?得给个路径。";
        return r;
    }
    std::string err;
    const std::string abs = resolve_path(raw, err);
    if (abs.empty()) {
        r.is_error = true;
        r.text = err;
        return r;
    }
    struct stat st {};
    if (stat(abs.c_str(), &st) != 0) {
        r.is_error = true;
        r.text = "打不开 " + abs;
        return r;
    }
    if (S_ISDIR(st.st_mode)) {
        r.is_error = true;
        r.text = abs + " 是目录,列它用 files.list。";
        return r;
    }
    // 必须是有普通文件。管道/字符设备读下去会把这条常连线程堵死 —— 而这个 daemon 只有
    // 一个 MCP 线程,堵住等于小智以后再也调不动工具。
    if (!S_ISREG(st.st_mode)) {
        r.is_error = true;
        r.text = abs + " 不是普通文件,读不了。";
        return r;
    }
    FILE *f = fopen(abs.c_str(), "rb");
    if (!f) {
        r.is_error = true;
        r.text = "打不开 " + abs;
        return r;
    }
    std::string data;
    char buf[8192];
    size_t n;
    while (data.size() < kReadMax && (n = fread(buf, 1, sizeof buf, f)) > 0)
        data.append(buf, std::min(n, kReadMax - data.size()));
    fclose(f);

    if (data.empty()) {
        r.text = abs + " 是空的。";
        return r;
    }
    if (looks_binary(data)) {
        r.is_error = true;
        r.text = abs + " 像是二进制文件,读不出文字(共 " + human_size((long long)st.st_size) + ")。";
        return r;
    }
    // 用 st_size 判有没有截断,别用 feof:文件正好 16 KB 时循环没碰到 EOF,feof 还是假。
    const bool truncated = (long long)st.st_size > (long long)data.size();
    r.text = abs + "(" + human_size((long long)st.st_size) + "):\n" + data;
    if (truncated) r.text += "\n…(文件太大,只读了前 16 KB)";
    return r;
}

const std::vector<Tool> &make_table() {
    static const std::vector<Tool> t = {
        {"device.status",
         "看这台设备现在的状态:电量、是否在充电、当前时间、前台正开着哪个 app。",
         "{\"type\":\"object\",\"properties\":{}}", t_device_status},
        {"apps.list",
         "列出这台设备上装了哪些 app(就是启动器网格上的那些)。",
         "{\"type\":\"object\",\"properties\":{}}", t_apps_list},
        {"tasks.list",
         "看「任务」(GTD)里的任务。默认只列还没完成的。",
         "{\"type\":\"object\",\"properties\":{\"status\":{\"type\":\"string\","
         "\"description\":\"只看某个状态:todo(未完成)或 done(已完成);不给就只看未完成\"},"
         "\"limit\":{\"type\":\"integer\",\"description\":\"最多几条,默认 20\"}}}",
         t_tasks_list},
        {"notes.list",
         "看「浮墨」里最近记的笔记。",
         "{\"type\":\"object\",\"properties\":{\"limit\":{\"type\":\"integer\","
         "\"description\":\"最多几条,默认 5\"}}}",
         t_notes_list},
        {"books.list",
         "看阅读器书架上有哪些书、每本读到百分之几了。",
         "{\"type\":\"object\",\"properties\":{\"limit\":{\"type\":\"integer\","
         "\"description\":\"最多几本,默认 10\"}}}",
         t_books_list},
        {"settings.get",
         "读这台设备的设置项(背光 backlight、音量 volume、主题 theme、字号 font_size 等)。",
         "{\"type\":\"object\",\"properties\":{\"key\":{\"type\":\"string\","
         "\"description\":\"设置项名字,比如 backlight/volume/theme;不给就把所有项都列出来\"}}}",
         t_settings_get},
        {"files.list",
         "列一个目录里有哪些文件和子目录(像文件管理器那样),用来找文件、看某个目录装了什么。",
         "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\","
         "\"description\":\"要列的目录,比如 ~/文档、~/Dicts 或相对 home 的路径;不给就列 home 本身\"}}}",
         t_files_list},
        {"files.read",
         "读一个文本文件的内容(最多 16 KB,超出只给前面一段)。只能读 home 目录里的文件。",
         "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\","
         "\"description\":\"要读的文件,比如 ~/文档/笔记.txt 或相对 home 的路径\"}},"
         "\"required\":[\"path\"]}",
         t_files_read},
    };
    return t;
}

}  // namespace

const std::vector<Tool> &tool_table() { return make_table(); }

const Tool *find_tool(const std::string &name) {
    for (const Tool &t : tool_table())
        if (name == t.name) return &t;
    return nullptr;
}

}  // namespace mcp
}  // namespace va
