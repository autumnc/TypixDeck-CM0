#include "txt_import.h"

#include "file_util.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iconv.h>
#include <string>
#include <vector>

namespace {

// ===========================================================================
// 一个只写 STORED 条目的 ZIP 打包器
// ===========================================================================
//
// EPUB 允许条目不压缩,而引擎的 ZipCatalog 两种都吃(见 ZipCatalog.cpp 的
// readStored)。不压缩就省掉了 deflate —— vendor 的 miniz 把写入口关掉了
// (MinizConfig.h),自己写 deflate 又没必要。代价只是产物大一点,而它是缓存,
// 排在书库外面。

uint32_t crc32_of(const std::string &data) {
    static uint32_t table[256];
    static bool ready = false;
    if(!ready) {
        for(uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for(int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        ready = true;
    }
    uint32_t c = 0xFFFFFFFFu;
    for(unsigned char ch : data) c = table[(c ^ ch) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

void put16(std::string &out, uint16_t v) {
    out.push_back((char)(v & 0xFF));
    out.push_back((char)((v >> 8) & 0xFF));
}

void put32(std::string &out, uint32_t v) {
    out.push_back((char)(v & 0xFF));
    out.push_back((char)((v >> 8) & 0xFF));
    out.push_back((char)((v >> 16) & 0xFF));
    out.push_back((char)((v >> 24) & 0xFF));
}

struct ZipWriter {
    struct Entry {
        std::string name;
        uint32_t crc = 0;
        uint32_t size = 0;
        uint32_t offset = 0;
    };

    std::string blob;
    std::vector<Entry> entries;

    void add(const std::string &name, const std::string &data) {
        Entry e;
        e.name = name;
        e.crc = crc32_of(data);
        e.size = (uint32_t)data.size();
        e.offset = (uint32_t)blob.size();

        put32(blob, 0x04034b50);   // local file header
        put16(blob, 20);           // version needed
        put16(blob, 0);            // flags
        put16(blob, 0);            // method: stored
        put16(blob, 0);            // mod time
        put16(blob, 0x21);         // mod date: 1980-01-01
        put32(blob, e.crc);
        put32(blob, e.size);
        put32(blob, e.size);
        put16(blob, (uint16_t)name.size());
        put16(blob, 0);            // extra len
        blob += name;
        blob += data;
        entries.push_back(std::move(e));
    }

    std::string finish() {
        const uint32_t dir_offset = (uint32_t)blob.size();
        for(const Entry &e : entries) {
            put32(blob, 0x02014b50);   // central directory header
            put16(blob, 20);           // version made by
            put16(blob, 20);           // version needed
            put16(blob, 0);            // flags
            put16(blob, 0);            // method: stored
            put16(blob, 0);
            put16(blob, 0x21);
            put32(blob, e.crc);
            put32(blob, e.size);
            put32(blob, e.size);
            put16(blob, (uint16_t)e.name.size());
            put16(blob, 0);            // extra
            put16(blob, 0);            // comment
            put16(blob, 0);            // disk
            put16(blob, 0);            // internal attrs
            put32(blob, 0);            // external attrs
            put32(blob, e.offset);
            blob += e.name;
        }
        const uint32_t dir_size = (uint32_t)blob.size() - dir_offset;

        put32(blob, 0x06054b50);       // end of central directory
        put16(blob, 0);
        put16(blob, 0);
        put16(blob, (uint16_t)entries.size());
        put16(blob, (uint16_t)entries.size());
        put32(blob, dir_size);
        put32(blob, dir_offset);
        put16(blob, 0);                // comment len
        return std::move(blob);
    }
};

// ===========================================================================
// 文本处理
// ===========================================================================

bool utf8_valid(const std::string &s) {
    const size_t n = s.size();
    size_t i = 0;
    while(i < n) {
        const unsigned char c = (unsigned char)s[i];
        size_t extra = 0;
        uint32_t cp = 0;
        if(c < 0x80) {
            ++i;
            continue;
        } else if((c & 0xE0) == 0xC0) {
            extra = 1;
            cp = c & 0x1Fu;
        } else if((c & 0xF0) == 0xE0) {
            extra = 2;
            cp = c & 0x0Fu;
        } else if((c & 0xF8) == 0xF0) {
            extra = 3;
            cp = c & 0x07u;
        } else {
            return false;
        }
        if(i + extra >= n) return false;
        for(size_t k = 1; k <= extra; ++k) {
            const unsigned char cc = (unsigned char)s[i + k];
            if((cc & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (cc & 0x3Fu);
        }
        // 过长编码和 UTF-16 代理区都不该出现在合法 UTF-8 里。
        if(extra == 1 && cp < 0x80) return false;
        if(extra == 2 && cp < 0x800) return false;
        if(extra == 3 && cp < 0x10000) return false;
        if(cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
        i += extra + 1;
    }
    return true;
}

// GB18030 → UTF-8。glibc 的 gconv 模块在设备上,静态链接下内部 mini-dlopen 也能
// 把模块捞起来。真起不来的话这里返回 false,上层报「不是 UTF-8」。
bool gb18030_to_utf8(const std::string &in, std::string *out) {
    iconv_t cd = iconv_open("UTF-8", "GB18030");
    if(cd == (iconv_t)-1) return false;
    // GB18030 的一至四字节序列转 UTF-8 最多膨胀 1.5 倍(两字节的汉字变三字节),
    // 两倍足够。
    std::string result(in.size() * 2 + 16, '\0');
    char *inbuf = const_cast<char *>(in.data());
    size_t inleft = in.size();
    char *outbuf = &result[0];
    size_t outleft = result.size();
    const size_t rc = iconv(cd, &inbuf, &inleft, &outbuf, &outleft);
    iconv_close(cd);
    if(rc == (size_t)-1 || inleft != 0) return false;
    result.resize(result.size() - outleft);
    *out = std::move(result);
    return true;
}

std::string escape_html(const std::string &text) {
    std::string out;
    out.reserve(text.size() + 16);
    for(char c : text) {
        switch(c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        default: out.push_back(c);
        }
    }
    return out;
}

std::string trim(const std::string &s) {
    size_t a = 0, b = s.size();
    while(a < b && ((unsigned char)s[a] <= ' ')) ++a;
    while(b > a && ((unsigned char)s[b - 1] <= ' ')) --b;
    return s.substr(a, b - a);
}

bool starts_with(const std::string &s, const char *prefix) {
    const size_t n = strlen(prefix);
    return s.size() >= n && memcmp(s.data(), prefix, n) == 0;
}

// 「第X章」这类中文标题里,序号之后必须紧跟一个章节字,否则「第二天」也会被当成
// 标题 —— 那在小说里太常见了。
bool is_cjk_heading(const std::string &line) {
    if(!starts_with(line, "第")) return false;
    size_t i = strlen("第");
    const size_t begin = i;
    while(i < line.size()) {
        const unsigned char c = (unsigned char)line[i];
        if(c >= '0' && c <= '9') {
            ++i;
            continue;
        }
        // 一二三四五六七八九十百千零两 —— 每个三字节。
        static const char *const kDigits[] = {"一", "二", "三", "四", "五", "六",
                                              "七", "八", "九", "十", "百", "千",
                                              "零", "两", "〇"};
        bool matched = false;
        for(const char *d : kDigits) {
            const size_t n = strlen(d);
            if(line.compare(i, n, d) == 0) {
                i += n;
                matched = true;
                break;
            }
        }
        if(!matched) break;
    }
    if(i == begin) return false;
    static const char *const kUnits[] = {"章", "节", "回", "卷", "篇", "部", "集"};
    for(const char *u : kUnits) {
        if(line.compare(i, strlen(u), u) == 0) return true;
    }
    return false;
}

bool is_en_heading(const std::string &line) {
    if(starts_with(line, "Chapter ") || starts_with(line, "CHAPTER ")) return true;
    if(starts_with(line, "chapter ")) return true;
    return false;
}

bool is_loose_heading(const std::string &line) {
    static const char *const kNames[] = {"序", "序言", "序章", "楔子", "前言",
                                         "后记", "尾声", "附录", "自序"};
    for(const char *n : kNames) {
        if(line == n) return true;
    }
    return false;
}

bool is_heading(const std::string &line) {
    if(line.empty() || line.size() > 64) return false;
    return is_cjk_heading(line) || is_en_heading(line) || is_loose_heading(line);
}

// 一章最多这么多个字节。设备上排一节的耗时跟正文量成正比,切小一点,第一次
// 翻页的等待就短一点 —— 代价只是 TOC 里的条目变多。
constexpr size_t kChunkBytes = 30 * 1024;

struct Chapter {
    std::string title;
    std::string body;  // 已经拼好的 <p>…</p>
};

// 按空行外的每一行 = 一段来切,遇到标题行就开新的一章。
std::vector<Chapter> split_chapters(const std::string &text) {
    std::vector<std::string> lines;
    size_t start = 0;
    while(start <= text.size()) {
        size_t end = text.find('\n', start);
        if(end == std::string::npos) end = text.size();
        std::string line = text.substr(start, end - start);
        if(!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(std::move(line));
        if(end == text.size()) break;
        start = end + 1;
    }

    struct Raw {
        std::string title;
        std::vector<std::string> paras;
    };
    std::vector<Raw> raws;
    bool saw_heading = false;
    for(const std::string &line : lines) {
        const std::string t = trim(line);
        if(is_heading(t)) {
            saw_heading = true;
            raws.push_back({t, {}});
            continue;
        }
        if(t.empty()) continue;
        if(raws.empty()) raws.push_back({std::string(), {}});
        raws.back().paras.push_back(t);
    }

    // 整本都没有标题:不硬塞「正文」,按节编号更像个目录。
    if(!saw_heading) {
        for(size_t i = 0; i < raws.size(); ++i)
            raws[i].title = "第 " + std::to_string(i + 1) + " 节";
    }

    std::vector<Chapter> out;
    for(const Raw &raw : raws) {
        const std::string base = raw.title.empty() ? std::string("正文") : raw.title;
        std::string body;
        size_t size = 0;
        int part = 0;
        for(const std::string &p : raw.paras) {
            const std::string html = "<p>" + escape_html(p) + "</p>\n";
            if(size > 0 && size + html.size() > kChunkBytes) {
                ++part;
                out.push_back({base + "（" + std::to_string(part) + "）", std::move(body)});
                body.clear();
                size = 0;
            }
            body += html;
            size += html.size();
        }
        if(!body.empty()) {
            if(part > 0)
                out.push_back({base + "（" + std::to_string(part + 1) + "）", std::move(body)});
            else
                out.push_back({base, std::move(body)});
        }
    }
    return out;
}

// ===========================================================================
// EPUB 组装
// ===========================================================================

const char *const kPageHead =
    "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
    "<!DOCTYPE html>\n"
    "<html xmlns=\"http://www.w3.org/1999/xhtml\" xml:lang=\"zh\">\n"
    "<head>\n<meta charset=\"utf-8\"/>\n<title>";
const char *const kPageMid =
    "</title>\n<link rel=\"stylesheet\" type=\"text/css\" href=\"../styles.css\"/>\n"
    "</head>\n<body>\n<section>\n<h1>";
const char *const kPageTail = "</h1>\n";

std::string build_epub(const std::string &book_title, const std::vector<Chapter> &chapters) {
    ZipWriter zip;
    zip.add("mimetype", "application/epub+zip");

    zip.add("META-INF/container.xml",
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<container version=\"1.0\" "
            "xmlns=\"urn:oasis:names:tc:opendocument:xmlns:container\">\n"
            "  <rootfiles>\n"
            "    <rootfile full-path=\"OEBPS/content.opf\" "
            "media-type=\"application/oebps-package+xml\"/>\n"
            "  </rootfiles>\n</container>\n");

    zip.add("OEBPS/styles.css",
            "body { line-height: 1.6; }\n"
            "h1 { font-size: 1.5em; margin: 0 0 1em 0; text-align: center; }\n"
            "p { margin: 0; text-indent: 2em; }\n");

    const std::string esc_title = escape_html(book_title);
    std::string manifest;
    std::string spine;
    std::string navlis;
    std::string navpoints;
    for(size_t i = 0; i < chapters.size(); ++i) {
        const Chapter &ch = chapters[i];
        const std::string esc_chapter_title = escape_html(ch.title);
        char n[24];
        snprintf(n, sizeof(n), "%04zu", i);
        const std::string id = n;

        std::string page;
        page.reserve(ch.body.size() + 320);
        page += kPageHead;
        page += esc_chapter_title;
        page += kPageMid;
        page += esc_chapter_title;
        page += kPageTail;
        page += ch.body;
        page += "</section>\n</body>\n</html>\n";
        zip.add("OEBPS/text/ch" + id + ".xhtml", page);

        manifest += "    <item id=\"ch" + id + "\" href=\"text/ch" + id +
                    ".xhtml\" media-type=\"application/xhtml+xml\"/>\n";
        spine += "    <itemref idref=\"ch" + id + "\"/>\n";
        navlis += "      <li><a href=\"text/ch" + id + ".xhtml\">" + esc_chapter_title +
                  "</a></li>\n";
        navpoints += "    <navPoint id=\"np" + id + "\" playOrder=\"" + std::to_string(i + 1) +
                     "\">\n      <navLabel><text>" + esc_chapter_title +
                     "</text></navLabel>\n      <content src=\"text/ch" + id +
                     ".xhtml\"/>\n    </navPoint>\n";
    }

    zip.add("OEBPS/nav.xhtml",
            "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
            "<html xmlns=\"http://www.w3.org/1999/xhtml\" "
            "xmlns:epub=\"http://www.idpf.org/2007/ops\">\n<head><title>目录</title></head>\n"
            "<body>\n  <nav epub:type=\"toc\" id=\"toc\">\n    <ol>\n" +
                navlis +
                "    </ol>\n  </nav>\n</body>\n</html>\n");

    zip.add("OEBPS/toc.ncx",
            "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
            "<ncx xmlns=\"http://www.daisy.org/z3986/2005/ncx/\" version=\"2005-1\">\n"
            "  <head><meta name=\"dtb:uid\" content=\"urn:uuid:typix-reader-txt\"/></head>\n"
            "  <docTitle><text>" +
                esc_title +
                "</text></docTitle>\n  <navMap>\n" + navpoints + "  </navMap>\n</ncx>\n");

    zip.add("OEBPS/content.opf",
            "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
            "<package xmlns=\"http://www.idpf.org/2007/opf\" version=\"3.0\" "
            "unique-identifier=\"uid\" xml:lang=\"zh\">\n"
            "  <metadata xmlns:dc=\"http://purl.org/dc/elements/1.1/\">\n"
            "    <dc:identifier id=\"uid\">urn:uuid:typix-reader-txt</dc:identifier>\n"
            "    <dc:title>" +
                esc_title +
                "</dc:title>\n"
                "    <dc:language>zh</dc:language>\n"
                "  </metadata>\n"
                "  <manifest>\n"
                "    <item id=\"nav\" href=\"nav.xhtml\" media-type=\"application/xhtml+xml\" "
                "properties=\"nav\"/>\n"
                "    <item id=\"ncx\" href=\"toc.ncx\" media-type=\"application/x-dtbncx+xml\"/>\n"
                "    <item id=\"css\" href=\"styles.css\" media-type=\"text/css\"/>\n" +
                manifest +
                "  </manifest>\n"
                "  <spine toc=\"ncx\">\n" +
                spine + "  </spine>\n</package>\n");

    return zip.finish();
}

}  // namespace

std::string txt_to_epub(const std::string &txt_path, const std::string &out_dir,
                        std::string *err) {
    const auto fail = [err](const char *msg) {
        if(err) *err = msg;
        return std::string();
    };

    const int64_t size = file_size(txt_path);
    if(size <= 0) return fail("这个文件读不出来");
    const int64_t mtime = file_mtime(txt_path);

    char name[64];
    snprintf(name, sizeof(name), "txt-%lld-%lld.epub", (long long)size, (long long)mtime);
    const std::string out_path = path_join(out_dir, name);
    if(file_exists(out_path)) return out_path;  // 源文件没动过,白拿

    const std::string raw = read_whole_file(txt_path);
    if(raw.empty()) return fail("这个文件是空的");

    std::string text;
    if(utf8_valid(raw)) {
        text = raw;
    } else if(gb18030_to_utf8(raw, &text)) {
        // 转出来了,继续。
    } else {
        return fail("这个 TXT 既不是 UTF-8 也不是 GB18030");
    }
    // BOM 会变成正文里的一个看不见的字符,清掉。
    if(text.size() >= 3 && (unsigned char)text[0] == 0xEF && (unsigned char)text[1] == 0xBB &&
       (unsigned char)text[2] == 0xBF)
        text.erase(0, 3);

    const std::vector<Chapter> chapters = split_chapters(text);
    if(chapters.empty()) return fail("这个 TXT 里没有正文");

    if(!ensure_dir_path(out_dir)) return fail("建不了缓存目录");

    std::string title = path_basename(txt_path);
    const std::string ext = path_ext(title);
    if(!ext.empty()) title.resize(title.size() - ext.size());

    const std::string blob = build_epub(title, chapters);
    const std::string tmp = out_path + ".tmp";
    FILE *f = fopen(tmp.c_str(), "wb");
    if(!f) return fail("缓存目录写不进去");
    const size_t wrote = fwrite(blob.data(), 1, blob.size(), f);
    const bool ok = (wrote == blob.size()) && (fclose(f) == 0);
    if(!ok) {
        fclose(f);
        remove_file_if_exists(tmp);
        return fail("写 EPUB 的时候出错了");
    }
    if(rename(tmp.c_str(), out_path.c_str()) != 0) {
        remove_file_if_exists(tmp);
        return fail("EPUB 落盘失败");
    }
    return out_path;
}
