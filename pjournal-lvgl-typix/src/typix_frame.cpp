#include "typix_frame.h"

#include <cstdio>
#include <cstdlib>
#include <utility>

namespace typix_frame {

namespace {

void put_u32(std::string &out, uint32_t v) {
    out.push_back((char)(v & 0xff));
    out.push_back((char)((v >> 8) & 0xff));
    out.push_back((char)((v >> 16) & 0xff));
    out.push_back((char)((v >> 24) & 0xff));
}

uint32_t get_u32(const char *p) {
    return (uint32_t)(unsigned char)p[0] | ((uint32_t)(unsigned char)p[1] << 8) |
           ((uint32_t)(unsigned char)p[2] << 16) | ((uint32_t)(unsigned char)p[3] << 24);
}

}  // namespace

void encode(const Frame &f, std::string &out) {
    out.reserve(out.size() + 5 + f.fields.size() * 8);
    out.push_back((char)f.op);
    put_u32(out, (uint32_t)f.fields.size());
    for(const std::string &s : f.fields) {
        put_u32(out, (uint32_t)s.size());
        out.append(s);
    }
}

std::string encode(const Frame &f) {
    std::string out;
    encode(f, out);
    return out;
}

long decode_frame(const char *buf, size_t len, Frame &frame) {
    if(len < 5) return 0;
    frame.op = (uint8_t)buf[0];
    uint32_t n = get_u32(buf + 1);
    if(n > kMaxFields) return -1;

    frame.fields.clear();
    frame.fields.reserve(n);
    size_t pos = 5;
    for(uint32_t i = 0; i < n; ++i) {
        if(len - pos < 4) return 0;
        uint32_t flen = get_u32(buf + pos);
        pos += 4;
        if(flen > kMaxFieldBytes) return -1;
        if(len - pos < flen) return 0;
        frame.fields.emplace_back(buf + pos, flen);
        pos += flen;
    }
    // 字段本身就超了 kMaxFrameBytes 也就说明这是个畸形帧(字段数 × 上限已经很大了,
    // 正常一侧不会这么发)。
    if(pos > kMaxFrameBytes) return -1;
    return (long)pos;
}

Frame make_frame(uint8_t op, std::vector<std::string> fields) {
    Frame f;
    f.op = op;
    f.fields = std::move(fields);
    return f;
}

std::string to_text(long v) {
    char buf[32];
    snprintf(buf, sizeof buf, "%ld", v);
    return buf;
}

long text_to_long(const std::string &s, long fallback) {
    if(s.empty()) return fallback;
    char *end = nullptr;
    long v = strtol(s.c_str(), &end, 10);
    if(end == s.c_str() || *end != '\0') return fallback;
    return v;
}

std::string bool_text(bool b) { return b ? "1" : "0"; }

bool text_to_bool(const std::string &s) { return s == "1" || s == "true"; }

}  // namespace typix_frame
