#include "fm_text.h"

#include "text_utils.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <iconv.h>

namespace {

constexpr int kTabWidth = 4;

// 前 64KB 的 NUL 占比就是「这是不是二进制」的判据。文本文件里出现 NUL 基本只有
// 一种情况:它就是二进制。UTF-16 除外 —— 那要先按 BOM 认出来。
bool looks_binary(const std::string &raw) {
    size_t n = raw.size() < 65536 ? raw.size() : 65536;
    size_t zeros = 0;
    for(size_t i = 0; i < n; ++i)
        if(raw[i] == '\0') ++zeros;
    return n > 0 && zeros * 100 > n;  // 超过 1% 就判二进制
}

// 转出来的串比原文长是常态(GBK 两字节 → UTF-8 三字节),按 4 倍开够。
bool iconv_convert(const char *from, const std::string &in, std::string &out) {
    iconv_t cd = iconv_open("UTF-8", from);
    if(cd == (iconv_t)-1) return false;

    std::string buffer(in.size() * 4 + 16, '\0');
    char *in_ptr = const_cast<char *>(in.data());
    size_t in_left = in.size();
    char *out_ptr = buffer.data();
    size_t out_left = buffer.size();

    // EILSEQ(非法序列)不当作失败:截到出错点为止,前面那部分照样能看。
    // 半个中文字比整篇打不开有用得多。
    size_t rc = iconv(cd, &in_ptr, &in_left, &out_ptr, &out_left);
    bool ok = (rc != (size_t)-1) || (errno == EILSEQ || errno == EINVAL);
    iconv_close(cd);
    if(!ok) return false;

    buffer.resize(buffer.size() - out_left);
    out.swap(buffer);
    return true;
}

void split_lines(const std::string &text, std::vector<std::string> &lines) {
    lines.clear();
    std::string cur;
    cur.reserve(128);
    for(char c : text) {
        if(c == '\n') {
            if(!cur.empty() && cur.back() == '\r') cur.pop_back();
            lines.push_back(cur);
            cur.clear();
        } else if(c == '\t') {
            // LVGL 的 label 不认识制表符,展开成空格,列对齐交给人眼。
            size_t pad = kTabWidth - (cur.size() % kTabWidth);
            cur.append(pad, ' ');
        } else if(c != '\r') {
            cur.push_back(c);
        }
    }
    if(!cur.empty()) lines.push_back(cur);
    // 空文件 / 只有换行:至少留一行,免得界面拿着空 vector 去取 [0]。
    if(lines.empty()) lines.push_back(std::string());
}

}  // namespace

bool fm_text_load(const std::string &path, TextDoc &out, size_t max_bytes) {
    out = TextDoc();

    FILE *fp = fopen(path.c_str(), "rb");
    if(!fp) {
        out.error = std::string("打开失败:") + strerror(errno);
        return false;
    }
    if(fseek(fp, 0, SEEK_END) != 0) {
        out.error = "定位失败";
        fclose(fp);
        return false;
    }
    long size = ftell(fp);
    if(size < 0) {
        out.error = "取文件大小失败";
        fclose(fp);
        return false;
    }
    rewind(fp);
    out.file_size = (uint64_t)size;

    size_t want = (size_t)size;
    if(want > max_bytes) {
        want = max_bytes;
        out.truncated = true;
    }

    std::string raw(want, '\0');
    size_t got = want ? fread(raw.data(), 1, want, fp) : 0;
    fclose(fp);
    raw.resize(got);

    if(raw.empty()) {
        out.ok = true;
        out.encoding = "UTF-8";
        out.lines.push_back(std::string());
        return true;
    }

    std::string text;
    if(raw.size() >= 3 && (unsigned char)raw[0] == 0xEF && (unsigned char)raw[1] == 0xBB &&
       (unsigned char)raw[2] == 0xBF) {
        out.encoding = "UTF-8 BOM";
        text = raw.substr(3);
    } else if(raw.size() >= 2 && (unsigned char)raw[0] == 0xFF && (unsigned char)raw[1] == 0xFE) {
        out.encoding = "UTF-16LE";
        if(!iconv_convert("UTF-16LE", raw.substr(2), text)) {
            out.encoding = "UTF-16LE";
            out.error = "UTF-16LE 转码失败";
            return false;
        }
    } else if(raw.size() >= 2 && (unsigned char)raw[0] == 0xFE && (unsigned char)raw[1] == 0xFF) {
        out.encoding = "UTF-16BE";
        if(!iconv_convert("UTF-16BE", raw.substr(2), text)) {
            out.error = "UTF-16BE 转码失败";
            return false;
        }
    } else if(utf8_valid(raw)) {
        out.encoding = "UTF-8";
        text = std::move(raw);
    } else if(looks_binary(raw)) {
        out.error = "这是二进制文件,不支持查看";
        return false;
    } else {
        // 不是合法 UTF-8、又不是二进制 —— 按中文环境的老习惯当 GBK 试。
        // 转不动就退回 Latin-1(单字节一一映射,永远成功),至少不会整篇打不开。
        if(iconv_convert("GBK", raw, text)) {
            out.encoding = "GBK";
        } else if(iconv_convert("ISO-8859-1", raw, text)) {
            out.encoding = "Latin-1";
        } else {
            out.encoding = "未知";
            text = std::move(raw);
        }
    }

    split_lines(text, out.lines);
    out.ok = true;
    return true;
}
