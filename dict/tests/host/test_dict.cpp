// 主机侧验词典内核。不开图形界面 —— 解析对不对、目录约定对不对,几秒钟就要能
// 拿到反馈,不用把东西推到设备上猜。
//
//   ./dict_test                            # 扫 ~/Dicts,取第一部
//   ./dict_test /media/sf_share            # 扫这个目录,取第一部
//   ./dict_test /media/sf_share/万象指掌    # 直接给词典目录
//   ./dict_test <词典目录> --dump 50        # 多打几条
//   ./dict_test <词典目录> --res 20         # 多列几个资源名
//   ./dict_test <词典目录> --links 1000     # @@@LINK 抽样条数(--links 0 跳过)
//   ./dict_test <词典目录> --lookup 一 漢語大字典

#include "dict/dictionary.h"
#include "dict/mdx_dict.h"
#include "file_util.h"
#include "util.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <sys/resource.h>
#include <vector>

namespace {

constexpr size_t kDumpDefault = 12;
constexpr size_t kResDefault = 12;
// @@@LINK 抽样每条要随机解一个记录块(近百毫秒),默认只抽这么多。
constexpr size_t kLinksDefault = 300;
constexpr size_t kSampleChars = 160;

long rss_kb() {
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
    return ru.ru_maxrss;  // Linux 上是 KB
}

// 头一个码点。看不懂的字节按 U+FFFD 计 —— 用来认「这条 key 是不是增补平面」。
uint32_t first_codepoint(const std::string &s) {
    if(s.empty()) return 0;
    const unsigned char c = s[0];
    int len = 1;
    uint32_t cp = c;
    if(c >= 0xF0) { len = 4; cp = c & 0x07; }
    else if(c >= 0xE0) { len = 3; cp = c & 0x0F; }
    else if(c >= 0xC0) { len = 2; cp = c & 0x1F; }
    else return c;
    if((int)s.size() < len) return 0xFFFD;
    for(int i = 1; i < len; ++i) {
        if(((unsigned char)s[i] & 0xC0) != 0x80) return 0xFFFD;
        cp = (cp << 6) | ((unsigned char)s[i] & 0x3F);
    }
    return cp;
}

// 头一个整字的字节。当前缀用得用这个 —— utf8_truncate 截断时会补一个「…」,
// 拿 "1…" 去搜当然一条都搜不到。
std::string first_glyph(const std::string &s) {
    if(s.empty()) return std::string();
    const unsigned char c = s[0];
    size_t len = 1;
    if(c >= 0xF0) len = 4;
    else if(c >= 0xE0) len = 3;
    else if(c >= 0xC0) len = 2;
    if(s.size() < len) return s;
    return s.substr(0, len);
}

std::string oneline(std::string s, size_t limit) {
    for(char &c : s) {
        if(c == '\n' || c == '\r' || c == '\t') c = ' ';
    }
    // 按 UTF-8 字符截,别在半个汉字上切断。
    if(utf8_count(s) > limit) s = utf8_truncate(s, limit);
    return s;
}

// 给的路径可能是一部词典目录、也可能是一堆词典的父目录。
bool resolve_dict(const std::string &path, dict::Dictionary &out) {
    out = dict::load_dictionary(path);
    if(out.ok()) return true;
    const std::vector<dict::Dictionary> all = dict::scan_dictionaries(path);
    if(all.empty()) return false;
    out = all.front();
    return true;
}

void dump_entries(dict::MdxDict &mdx, const std::vector<std::string> &keys, size_t limit) {
    printf("\n— 词条样本(按字节序,共 %zu 条,这里列 %zu 条)—\n", mdx.entry_count(),
           std::min(limit, mdx.entry_count()));
    const size_t n = std::min(limit, mdx.entry_count());
    for(size_t i = 0; i < n; ++i) {
        std::string def;
        const bool ok = mdx.lookup(keys[i], def);
        printf("  [%zu] %s  %s  %zu 字节正文\n", i, keys[i].c_str(), ok ? "✓" : "✗",
               def.size());
        if(ok) printf("      %s\n", oneline(def, kSampleChars).c_str());
    }
}

}  // namespace

int main(int argc, char **argv) {
    std::string path;
    size_t dump_n = kDumpDefault;
    size_t res_n = kResDefault;
    size_t link_n = kLinksDefault;
    std::vector<std::string> lookups;
    std::string find_sub;   // --find: 列 mdd 里名字含它的资源
    std::string scan_sub;   // --scan: 抽样查词,打含它的正文(看 <img> 是怎么写的)
    for(int i = 1; i < argc; ++i) {
        if(strcmp(argv[i], "--dump") == 0 && i + 1 < argc) dump_n = (size_t)atoi(argv[++i]);
        else if(strcmp(argv[i], "--res") == 0 && i + 1 < argc) res_n = (size_t)atoi(argv[++i]);
        else if(strcmp(argv[i], "--links") == 0 && i + 1 < argc) link_n = (size_t)atoi(argv[++i]);
        else if(strcmp(argv[i], "--find") == 0 && i + 1 < argc) find_sub = argv[++i];
        else if(strcmp(argv[i], "--scan") == 0 && i + 1 < argc) scan_sub = argv[++i];
        else if(strcmp(argv[i], "--lookup") == 0) {
            while(i + 1 < argc && argv[i + 1][0] != '-') lookups.push_back(argv[++i]);
        } else if(path.empty()) path = argv[i];
    }
    if(path.empty()) path = home_dir() + "/Dicts";

    dict::Dictionary d;
    if(!resolve_dict(path, d)) {
        printf("没找到词典:%s\n", path.c_str());
        return 1;
    }
    printf("词典:%s\n  mdx: %s\n", d.name.c_str(), d.mdx_path.c_str());
    if(!d.mdd_path.empty()) printf("  mdd: %s\n", d.mdd_path.c_str());
    if(!d.css_path.empty()) printf("  css: %s\n", d.css_path.c_str());

    // — mdx —
    const long rss_before = rss_kb();
    const auto t0 = std::chrono::steady_clock::now();
    dict::MdxDict mdx;
    if(!mdx.open(d.mdx_path)) {
        printf("打开 mdx 失败:%s\n", mdx.error().c_str());
        return 1;
    }
    const auto t1 = std::chrono::steady_clock::now();
    const double open_ms =
        std::chrono::duration<double, std::milli>(t1 - t0).count();
    printf("\n— mdx —\n");
    printf("  引擎版本: %s   Encoding: %s   Encrypted: %s\n",
           mdx.header().engine_version.c_str(),
           mdx.header().encoding.empty() ? "(无)" : mdx.header().encoding.c_str(),
           mdx.header().encrypted ? "是" : "否");
    printf("  Stripkey: %s   KeyCaseSensitive: %s\n",
           mdx.header().strip_key ? "Yes" : "No",
           mdx.header().case_sensitive ? "Yes" : "No");
    printf("  词条数: %zu\n", mdx.entry_count());
    {
        // key 文本本身占多少、索引表占多少 —— 大词典上这两项决定了开屏后还剩多少
        // 内存给排版和字体。
        size_t key_bytes = 0;
        for(size_t i = 0; i < mdx.entry_count(); ++i) key_bytes += mdx.key_at(i).size();
        printf("  key 文本合计: %.1f MB   索引表: %.1f MB\n", key_bytes / 1048576.0,
               sizeof(void *) * 2.0 * mdx.entry_count() / 1048576.0);
    }
    printf("  打开耗时: %.0f ms    RSS: %.1f MB → %.1f MB\n", open_ms, rss_before / 1024.0,
           rss_kb() / 1024.0);

    std::vector<std::string> keys;
    if(dump_n > 0) {
        const size_t n = std::min(dump_n, mdx.entry_count());
        for(size_t i = 0; i < n; ++i) keys.push_back(mdx.key_at(i));
    }
    printf("  头几条 key: ");
    for(size_t i = 0; i < std::min<size_t>(6, keys.size()); ++i)
        printf("%s%s", i ? " / " : "", keys[i].c_str());
    printf("\n  末几条 key: ");
    for(size_t i = mdx.entry_count(); i-- > 0 && i + 6 > mdx.entry_count();)
        printf("%s U+%05X ", mdx.key_at(i).c_str(), first_codepoint(mdx.key_at(i)));
    printf("\n");

    dump_entries(mdx, keys, dump_n);

    // 前缀搜索:拿第一条 key 的头一个整字当词头,顺便验二分没跑偏。
    if(mdx.entry_count() > 0) {
        const std::string p = first_glyph(mdx.key_at(0));
        const std::vector<std::string> hits = mdx.prefix(p, 8);
        printf("\n— 前缀搜索 \"%s\"(最多 8 条,命中 %zu 条)—\n", p.c_str(), hits.size());
        for(const std::string &k : hits) printf("  %s\n", k.c_str());
    }

    // 增补平面。三字节码点(U+FFFF 及以下)以 E0–EF 打头,四字节(F0–F4)整个落在增补区,
    // 所以按字节序它们必然连成一段。三分量数一遍,再从 B 区(U+20000–2FFFF,也就是
    // CSS 里 unicode-range 点名的那批)的头一条开始查。
    {
        printf("\n— 增补平面 —\n");
        size_t quad = 0, ext_b = 0, pua_b = 0, first_b = mdx.entry_count();
        for(size_t i = 0; i < mdx.entry_count(); ++i) {
            const uint32_t cp = first_codepoint(mdx.key_at(i));
            if(cp < 0x10000) continue;
            ++quad;
            if(cp < 0x20000) continue;  // 增补 PUA-A / 兼容补充,不在 B 区
            if(cp < 0x30000) {
                if(first_b == mdx.entry_count()) first_b = i;
                ++ext_b;
            } else if(cp >= 0xF0000) {
                ++pua_b;  // 私用区
            }
        }
        printf("  四字节码点的 key: %zu 条;其中 B 区(U+20000–2FFFF) %zu 条,私用区 %zu 条\n",
               quad, ext_b, pua_b);
        for(size_t i = first_b, n = 0; i < mdx.entry_count() && n < 5; ++i, ++n) {
            const std::string &k = mdx.key_at(i);
            std::string def;
            const auto t = std::chrono::steady_clock::now();
            const bool ok = mdx.lookup(k, def);
            const double ms = std::chrono::duration<double, std::milli>(
                                  std::chrono::steady_clock::now() - t)
                                  .count();
            printf("  %s U+%05X → %s  %.1f ms  正文 %zu 字节\n", k.c_str(), first_codepoint(k),
                   ok ? "命中" : "没有", ms, def.size());
            if(ok) printf("      %s\n", oneline(def, 100).c_str());
        }
        // 同一条连查三次:头一遍常常在等盘(vboxsf 上尤其),后两遍块已在缓存里 ——
        // 中间那个数才是设备上「一次查词」的代价。
        if(first_b < mdx.entry_count()) {
            const std::string k = mdx.key_at(first_b);
            std::string def;
            double t[3] = {0, 0, 0};
            for(int r = 0; r < 3; ++r) {
                const auto a = std::chrono::steady_clock::now();
                mdx.lookup(k, def);
                t[r] = std::chrono::duration<double, std::milli>(
                           std::chrono::steady_clock::now() - a)
                           .count();
            }
            printf("  同一条连查三次: %.1f / %.1f / %.1f ms(头一遍含读盘)\n", t[0], t[1], t[2]);
        }
    }

    // @@@LINK 抽样:整表遍历太慢,按等距抽样查一遍,看转发条目有多少、最深跟几跳。
    // 每次抽样都是一次随机块解压(约 100ms),所以条数用 --links 控制,默认只抽 300。
    // 回看一遍同样的 key。第一遍在等盘,第二遍页缓存已经热了 —— 两个数一比就知道
    // 那 100ms 里有多少是 IO、多少是解压(设备上盘快,该看的是后者)。
    if(link_n > 0 && mdx.entry_count() > 0) {
        const size_t step = std::max<size_t>(1, mdx.entry_count() / link_n);
        size_t checked = 0, links = 0, hit = 0, max_hop = 0;
        double warm_ms = 0;
        const size_t dec_before = mdx.block_decodes();
        const auto t = std::chrono::steady_clock::now();
        for(size_t i = 0; i < mdx.entry_count(); i += step) {
            std::string def;
            ++checked;
            if(!mdx.lookup(mdx.key_at(i), def)) continue;
            ++hit;
            const int hop = mdx.last_link_hops();
            if(hop > 0) {
                ++links;
                if(hop > max_hop) max_hop = hop;
            }
        }
        const double ms = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - t)
                              .count();
        const size_t decodes = mdx.block_decodes() - dec_before;
        for(size_t i = 0; i < mdx.entry_count(); i += step) {
            std::string def;
            const auto a = std::chrono::steady_clock::now();
            mdx.lookup(mdx.key_at(i), def);
            warm_ms += std::chrono::duration<double, std::milli>(
                           std::chrono::steady_clock::now() - a)
                           .count();
        }
        printf("\n— @@@LINK 抽样 —\n  查了 %zu 条:命中 %zu,其中转发 %zu 条(%.1f%%),最深 %zu 跳\n",
               checked, hit, links, hit ? 100.0 * links / hit : 0.0, max_hop);
        printf("  冷: %.0f ms(每条 %.1f ms,解压 %zu 块)\n", ms, checked ? ms / checked : 0.0,
               decodes);
        printf("  热: %.0f ms(每条 %.1f ms)\n", warm_ms, checked ? warm_ms / checked : 0.0);
    }

    // 抽样找含某个片段的正文 —— 主要用来确认 <img> 的 src 到底怎么写(是
    // "./01/001.gif" 还是 "\01\001.gif"),P2 的资源名映射照着它做。
    if(!scan_sub.empty() && mdx.entry_count() > 0) {
        printf("\n— 正文里找 \"%s\" —\n", scan_sub.c_str());
        const size_t step = std::max<size_t>(1, mdx.entry_count() / 400);
        size_t shown = 0, found = 0;
        for(size_t i = 0; i < mdx.entry_count() && shown < 5; i += step) {
            std::string def;
            if(!mdx.lookup(mdx.key_at(i), def)) continue;
            const size_t at = def.find(scan_sub);
            if(at == std::string::npos) continue;
            ++found;
            printf("  %s\n      …%s…\n", mdx.key_at(i).c_str(),
                   oneline(def.substr(at > 40 ? at - 40 : 0, 160), 160).c_str());
            ++shown;
        }
        printf("  (抽 400 条里找到 %zu 条含它)\n", found);
    }

    if(!lookups.empty()) {
        printf("\n— 指定查词 —\n");
        for(const std::string &w : lookups) {
            const size_t before = mdx.block_decodes();
            const auto t = std::chrono::steady_clock::now();
            std::string def;
            const bool ok = mdx.lookup(w, def);
            const double ms = std::chrono::duration<double, std::milli>(
                                  std::chrono::steady_clock::now() - t)
                                  .count();
            printf("  %s → %s  %.1f ms  记录块解压 %zu 次  正文 %zu 字节\n", w.c_str(),
                   ok ? "命中" : "没有", ms, mdx.block_decodes() - before, def.size());
            if(ok) printf("      %s\n", oneline(def, kSampleChars).c_str());
        }
    }

    // — mdd —
    if(d.mdd_path.empty()) {
        printf("\n(没有 mdd)\n");
        return 0;
    }
    const long rss_mdx = rss_kb();
    const auto t2 = std::chrono::steady_clock::now();
    dict::MdxDict mdd;
    if(!mdd.open(d.mdd_path)) {
        printf("\n打开 mdd 失败:%s\n", mdd.error().c_str());
        return 1;
    }
    const double mdd_ms = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - t2)
                              .count();
    printf("\n— mdd —\n");
    printf("  引擎版本: %s   Encoding: %s\n", mdd.header().engine_version.c_str(),
           mdd.header().encoding.empty() ? "(无)" : mdd.header().encoding.c_str());
    printf("  资源数: %zu   打开耗时: %.0f ms   RSS: %.1f MB → %.1f MB\n",
           mdd.entry_count(), mdd_ms, rss_mdx / 1024.0, rss_kb() / 1024.0);

    const size_t n = std::min(res_n, mdd.entry_count());
    printf("— 资源样本(共 %zu 个,这里列 %zu 个)—\n", mdd.entry_count(), n);
    for(size_t i = 0; i < n; ++i) {
        const std::string &name = mdd.key_at(i);
        std::string raw;
        const bool ok = mdd.resource(name, raw);
        printf("  %s  %s  %zu 字节", name.c_str(), ok ? "✓" : "✗", raw.size());
        if(ok && raw.size() >= 8) {
            printf("  头八字节 %02x %02x %02x %02x %02x %02x %02x %02x", (unsigned char)raw[0],
                   (unsigned char)raw[1], (unsigned char)raw[2], (unsigned char)raw[3],
                   (unsigned char)raw[4], (unsigned char)raw[5], (unsigned char)raw[6],
                   (unsigned char)raw[7]);
        }
        printf("\n");
    }

    // 按名字找资源 —— 内嵌字体的资源名要照 CSS 里 url('./x.woff') 的那一套去对。
    if(!find_sub.empty()) {
        printf("\n— 名字含 \"%s\" 的资源 —\n", find_sub.c_str());
        size_t hits = 0, shown = 0;
        for(size_t i = 0; i < mdd.entry_count(); ++i) {
            const std::string &name = mdd.key_at(i);
            if(name.find(find_sub) == std::string::npos) continue;
            ++hits;
            if(shown >= 40) continue;
            ++shown;
            std::string raw;
            const bool ok = mdd.resource(name, raw);
            printf("  %s  %s  %zu 字节", name.c_str(), ok ? "✓" : "✗", raw.size());
            if(ok && raw.size() >= 8) {
                printf("  头八字节 %02x %02x %02x %02x %02x %02x %02x %02x", (unsigned char)raw[0],
                       (unsigned char)raw[1], (unsigned char)raw[2], (unsigned char)raw[3],
                       (unsigned char)raw[4], (unsigned char)raw[5], (unsigned char)raw[6],
                       (unsigned char)raw[7]);
            }
            printf("\n");
        }
        printf("  共 %zu 个含 \"%s\"\n", hits, find_sub.c_str());
    }
    return 0;
}
