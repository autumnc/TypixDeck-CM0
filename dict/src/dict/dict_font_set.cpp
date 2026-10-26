#include "dict/dict_font_set.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <utility>
#include <vector>

#include <dirent.h>

#include "dict/dict_log.h"
#include "dict/font_cache.h"
#include "dict/mdx_dict.h"
#include "dict/resource_name.h"

namespace dict {

namespace {

double now_ms() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

// FontChain 里有 8 个槽(reader::FontChain::kMaxFaces,是私有的,改不动)。留一个
// 给兜底字体,所以一条链最多挂 7 支内嵌字体。万象指掌的 body 链有 8 个名字,其中一个
// (FSung-SW-P0)在 mdd 里根本不存在,正好 7 支落地。
constexpr size_t kMaxChainFaces = 7;

// 全部内嵌字体的字节预算。万象指掌那 14 支加起来 ≈41MB(sysdb02.woff 一支就 22MB),
// 设备 400MB 内存、mdx 索引已占 86MB,这个量级还能容,但不设上限就是个可以吃光内存
// 的坑(mdd 里塞几十支大字体)。超了的那支跳过,渲染时退回链尾的兜底字体 —— 掉样式,
// 不掉字。
constexpr size_t kMaxFontBytes = 48u * 1024u * 1024u;

std::string lower_copy(const std::string &s) {
    std::string out = s;
    for(char &c : out) c = (char)std::tolower((unsigned char)c);
    return out;
}

// dirs 里所有 .ttf/.otf/.ttc,按「目录给的顺序 + 目录内字典序」排成一张表。
// readdir 的顺序看文件系统实现,排一下保证同一个目录每次挑到同一支。
std::vector<std::string> list_font_files(const std::vector<std::string> &dirs) {
    std::vector<std::string> all;
    for(const std::string &dir : dirs) {
        DIR *d = opendir(dir.c_str());
        if(d == nullptr) continue;
        std::vector<std::string> here;
        while(struct dirent *e = readdir(d)) {
            const std::string name = e->d_name;
            const size_t dot = name.rfind('.');
            if(dot == std::string::npos) continue;
            const std::string ext = lower_copy(name.substr(dot));
            if(ext != ".ttf" && ext != ".otf" && ext != ".ttc") continue;
            here.push_back(dir + "/" + name);
        }
        closedir(d);
        std::sort(here.begin(), here.end());
        all.insert(all.end(), here.begin(), here.end());
    }
    return all;
}

// CSS 的 family 名可以带引号:'Calibri Light' / "Calibri Light"。
std::string unquote_trim(const std::string &s) {
    size_t b = 0, e = s.size();
    while(b < e && std::isspace((unsigned char)s[b])) ++b;
    while(e > b && std::isspace((unsigned char)s[e - 1])) --e;
    if(e > b && (s[b] == '\'' || s[b] == '"') && s[e - 1] == s[b]) {
        ++b;
        --e;
    }
    return s.substr(b, e - b);
}

uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
uint16_t be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}
void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

// 万象指掌这 14 支字体是同一套工具压出来的,WOFF 头里有两处系统性的毛病,而 FreeType
// 对 WOFF 头的检查一点不让(全在 sfwoff.c 的 woff_font_open 里),结果是**扩展平面那几支
// 全被拒收** —— 不修就是一整片增补区掉豆腐:
//
//   1. 没有私有块的字体,privOffset=0 却 privLength=21(作者删了私有块、字段忘了清)。
//      FreeType 判「offset 为 0 而 length 非 0」为非法头。sysdb02.woff、FSung-SW-*.woff、
//      FZ-WL.woff 都是这一条 —— 正好是 BMP 平面、扩展 B/增补区那几支。
//   2. zhuyin.woff 的 length 字段比文件实际字节少 1429(尾部多挂了一段),而 FreeType
//      要求 length 与拿到的字节数**严格相等**。
//
// 只认 wOFF 签名(wOF2 走 brotli,没这两处毛病),只在字段确实自相矛盾时动手,改的是
// 我们手里这份拷贝 —— mdd 每次重新取字节,不会污染下一次读取。
void repair_woff(std::vector<uint8_t> &b) {
    constexpr size_t kHeader = 44, kDirEntry = 20;
    if(b.size() < kHeader || std::memcmp(b.data(), "wOFF", 4) != 0) return;

    const uint32_t length = be32(&b[8]);
    const uint16_t num = be16(&b[12]);
    if(be32(&b[36]) == 0 && be32(&b[40]) != 0) put_be32(&b[40], 0);  // 毛病 1

    // 毛病 2 得先确认那把 length 是「表数据的真实结尾」才敢往下截:表目录之后紧跟着
    // 按 offset 排的表数据(FreeType 也这么要求),把它们首尾相接算一遍。
    if(length >= b.size() || num == 0) return;
    if(kHeader + (size_t)kDirEntry * num > b.size()) return;
    std::vector<std::pair<uint32_t, uint32_t>> tables;  // offset → compLength
    tables.reserve(num);
    for(uint16_t i = 0; i < num; ++i) {
        const uint8_t *e = &b[kHeader + (size_t)kDirEntry * i];
        tables.emplace_back(be32(e + 4), be32(e + 8));
    }
    std::sort(tables.begin(), tables.end());
    uint64_t end = kHeader + (uint64_t)kDirEntry * num;
    for(const auto &t : tables) end += ((uint64_t)t.second + 3) & ~(uint64_t)3;
    if(be32(&b[24]) != 0) end += be32(&b[28]);      // meta 块
    if(be32(&b[36]) != 0) end += be32(&b[40]);      // priv 块(毛病 1 已把它清掉)
    if(end == length) b.resize(length);
}

}  // namespace

DictFontSet::DictFontSet() = default;
DictFontSet::~DictFontSet() = default;

size_t DictFontSet::load(const MdxDict &mdd, const std::vector<FontFaceRule> &rules,
                         const std::string &fallback_path,
                         const std::string &extension_path,
                         const std::string &css_path) {
    // 重新 load 等于换一部词典:链里存的是 Face* 和 bytes 的地址,先把链撤干净。
    chains_.clear();
    by_family_.clear();
    faces_.clear();
    fallback_.reset();
    extension_.reset();
    bytes_ = 0;

    // 链尾那两支系统字体(通用兜底 / 扩展区尾)都走这条路:字节归 FreeType 借的路径,
    // 所以 Face 只存 font,不存 bytes。
    auto open_system_face = [](const std::string &path, const char *what,
                               const char *family) -> std::unique_ptr<Face> {
        if(path.empty()) return nullptr;
        auto f = std::make_unique<Face>();
        f->font = std::make_unique<reader::FreeTypeFont>();
        if(!f->font->init(path)) {
            log_verbose("%s字体打不开,链尾跳过它:%s", what, path.c_str());
            return nullptr;
        }
        f->family = family;
        return f;
    };
    fallback_ = open_system_face(fallback_path, "兜底", "(fallback)");
    extension_ = open_system_face(extension_path, "扩展区", "(extension)");

    // 取字节那一步(解压 mdd 记录块 + hex 解码)是这整段里最贵的 —— 万象指掌 12 支
    // 实测 8.9 秒,而 FreeType 用它建 face 只要 1 秒。字节是完全确定的,所以第一次
    // 取完就落到磁盘上,以后直接读。
    FontCache cache(font_cache_key(mdd.path(), css_path));
    const bool cached = cache.valid(rules);
    if(cached) log_verbose("内嵌字体用磁盘缓存:%s", cache.dir().c_str());

    size_t budget = kMaxFontBytes;
    size_t loaded = 0;
    double extract_ms = 0, face_ms = 0;
    for(size_t ri = 0; ri < rules.size(); ++ri) {
        const FontFaceRule &rule = rules[ri];

        // 只写 local(...) 的规则(万象指掌的 FSung-F / FSung-X)没有 url,永远取
        // 不到字节。缓存清单里逐条都要有个交代(否则下一次整份清单就对不上了),
        // 所以这条也记一笔。
        if(rule.url.empty() || rule.family.empty()) {
            if(!cached) cache.put_missing(ri);
            log_verbose("跳过 @font-face %s:没有 url(src 只有 local)",
                        rule.family.c_str());
            continue;
        }

        std::vector<uint8_t> bytes;
        if(cached) {
            if(!cache.load_bytes(ri, bytes)) {
                // 清单说这条是 m(当初就没取到),或者字节文件读不出来 —— 两种都
                // 只当「这条没有」,不影响别的。
                continue;
            }
        } else {
            const double t0 = now_ms();
            std::string raw, hit;
            for(const std::string &cand : resource_candidates(rule.url)) {
                if(mdd.resource(cand, raw) && !raw.empty()) {
                    hit = cand;
                    break;
                }
            }
            if(hit.empty()) {
                cache.put_missing(ri);
                log_verbose("@font-face %s 的资源不在 mdd 里:%s", rule.family.c_str(),
                            rule.url.c_str());
                continue;
            }
            bytes.assign(raw.begin(), raw.end());
            repair_woff(bytes);
            extract_ms += now_ms() - t0;
        }

        // 预算只算真装上的那些。超预算的这条不记账(记了反而是假的):下一次跑,
        // 前面几条的大小一模一样,走到这里还是同样超,结果一致。
        if(bytes.size() > budget) {
            log_verbose("@font-face %s 有 %.1f MB,超过剩余预算,跳过", rule.family.c_str(),
                        (double)bytes.size() / (1024.0 * 1024.0));
            continue;
        }

        auto f = std::make_unique<Face>();
        f->bytes = std::move(bytes);
        const double t1 = now_ms();
        f->font = std::make_unique<reader::FreeTypeFont>();
        // bytes 归 Face 所有(unique_ptr 后面搬家也不动 data()),FreeType 只是借用。
        if(!f->font->initMemory(f->bytes.data(), f->bytes.size())) {
            if(!cached) cache.put_missing(ri);
            log_verbose("@font-face %s 建 face 失败(%.0f KB)", rule.family.c_str(),
                        (double)f->bytes.size() / 1024.0);
            continue;
        }
        face_ms += now_ms() - t1;
        // 装成功才落盘 —— 落早了的那些下回还得再建一次 face、再失败一次,白占地方。
        if(!cached) cache.put_bytes(ri, f->bytes);
        f->family = rule.family;
        bytes_ += f->bytes.size();
        budget -= f->bytes.size();
        by_family_[lower_copy(unquote_trim(rule.family))].push_back(f.get());
        faces_.push_back(std::move(f));
        ++loaded;
    }
    if(!cached) cache.commit();

    log_verbose("内嵌字体装载 %zu 支,常驻 %.1f MB;兜底字体 %s,扩展区尾字体 %s", loaded,
                (double)bytes_ / (1024.0 * 1024.0), fallback_ ? "有" : "无",
                extension_ ? "有" : "无");
    // 这两笔账是「缓存该缓存什么」的依据:extract 是从 mdd 取字节(解压记录块 + hex
    // 解码),face 是 FreeType 把 woff 里的表 inflate 出来。哪一头大就缓存哪一头。
    log_verbose("字体耗时:取字节 %.0f ms,建 face %.0f ms%s", extract_ms, face_ms,
                cached ? "(取字节已跳过)" : "");
    return loaded;
}

reader::FontChain &DictFontSet::chain_for(const std::string &family_list) {
    const auto cached = chains_.find(family_list);
    if(cached != chains_.end()) return *cached->second;

    auto chain = std::make_unique<reader::FontChain>();
    size_t added = 0;
    // 逗号列表逐个解析。挂载顺序就是优先级:FontChain 挑 face 时同分取先挂的,所以
    // 正文那一支必须在最前面 —— CSS 的 font-family 顺序本身就有这个含义。
    size_t i = 0;
    while(i <= family_list.size() && added < kMaxChainFaces) {
        const size_t comma = family_list.find(',', i);
        const std::string name =
            lower_copy(unquote_trim(family_list.substr(i, comma == std::string::npos
                                                             ? std::string::npos
                                                             : comma - i)));
        i = comma == std::string::npos ? family_list.size() + 1 : comma + 1;
        if(name.empty()) continue;
        const auto found = by_family_.find(name);
        if(found == by_family_.end()) continue;  // 名字在 CSS 里但 mdd 没这支
        for(Face *face : found->second) {
            if(added >= kMaxChainFaces) break;
            if(chain->add(face->font.get())) ++added;
        }
    }
    // 链尾的兜底:内嵌字体认不出的码点(比如某支 woff 装失败、或欧洲字母)交给
    // 系统的中文字体,免得整条链量不出字、正文一片空白。
    if(fallback_) chain->add(fallback_->font.get());

    // 再往后是扩展区尾字体。它一个 BMP 汉字都没有,挂在兜底之后所以永远抢不到常用字,
    // 只有前面所有 face 都不认的扩展平面码点才轮到它(SPTICIHAI3.0-Medium-plane02
    // 能补到扩展 C–F,而内嵌的 ZhongHuaSongPlane02-SW 基本只到扩展 B)。
    if(extension_) chain->add(extension_->font.get());

    // 一个内嵌 face 都没挂上 —— 这个 family 名在 mdd 里不存在(CSS 里写着 sans-serif /
    // Calibri / "hei_xdhy",或者把 ZhongHuaSongPlane00-SW 笔误成 ZhongHuaSongPlane00)。
    // 只留兜底那一支的话,连「数」「又」这种常用字都会掉豆腐。改用默认正文链。
    if(added == 0 && !default_family_.empty() && family_list != default_family_) {
        log_verbose("family「%s」没有对应的内嵌字体,退回默认正文链", family_list.c_str());
        return chain_for(default_family_);
    }
    reader::FontChain *raw = chain.get();
    chains_.emplace(family_list, std::move(chain));
    return *raw;
}

std::string find_fallback_font(const std::vector<std::string> &dirs) {
    static const uint32_t kProbe[] = {0x4E00, 0x6570, 0x6F22, 0x5B57};  // 一 数 漢 字
    // 走两趟:第一趟只肯要非粗体的,一支都没有(目录里只有粗体)才收第二趟记住的那支。
    // 目录内是按字典序排的,设备 ~/.fonts 里 Go-Lava-NF-B.ttf 恰好排在
    // Go-LavaPropo-NF-R.ttf 前面,不拦一下兜底字形会一路是粗体。
    std::string bold_only;
    for(const std::string &path : list_font_files(dirs)) {
        reader::FreeTypeFont face;
        if(!face.init(path)) continue;
        bool ok = true;
        for(uint32_t cp : kProbe) {
            if(!face.hasGlyph(cp)) {
                ok = false;
                break;
            }
        }
        if(!ok) continue;
        if(!face.bold()) return path;
        if(bold_only.empty()) bold_only = path;
    }
    return bold_only;
}

std::string find_extension_font(const std::vector<std::string> &dirs) {
    // 判据与 find_fallback_font 互补(有扩展 B、没有 BMP 汉字),同一支不会被挑两遍。
    for(const std::string &path : list_font_files(dirs)) {
        reader::FreeTypeFont face;
        if(!face.init(path)) continue;
        if(face.hasGlyph(0x20000) && !face.hasGlyph(0x4E00)) return path;
    }
    return std::string();
}

}  // namespace dict
