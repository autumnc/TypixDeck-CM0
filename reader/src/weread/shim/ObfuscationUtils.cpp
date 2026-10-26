#include "ObfuscationUtils.h"

#include <cstdio>
#include <cstring>

namespace obfuscation {

namespace {

constexpr size_t kKeyLen = 6;

// 本机密钥。原来是 eFuse MAC,这边用 machine-id 混成一个 6 字节常量 —— 稳定、
// 不落盘、换机器就不同。machine-id 读不到就退到一个固定值(仍然是「不明文」,
// 只是不再跟机器绑定)。
void deviceKey(uint8_t out[kKeyLen]) {
    uint8_t seed[64] = {};
    size_t len = 0;
    if(FILE *f = ::fopen("/etc/machine-id", "rb")) {
        len = ::fread(seed, 1, sizeof(seed), f);
        ::fclose(f);
    }
    if(len == 0) {
        static const char kFallback[] = "typix-reader-weread";
        ::memcpy(seed, kFallback, sizeof(kFallback) - 1);
        len = sizeof(kFallback) - 1;
    }
    uint32_t h = 2166136261u;
    for(size_t i = 0; i < len; ++i) {
        h ^= seed[i];
        h *= 16777619u;
    }
    for(size_t i = 0; i < kKeyLen; ++i) {
        out[i] = (uint8_t)(h >> ((i % 4) * 8));
        h = h * 1664525u + 1013904223u;
    }
}

const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

int b64Value(char c) {
    if(c >= 'A' && c <= 'Z') return c - 'A';
    if(c >= 'a' && c <= 'z') return c - 'a' + 26;
    if(c >= '0' && c <= '9') return c - '0' + 52;
    if(c == '+') return 62;
    if(c == '/') return 63;
    return -1;
}

// 宽松解码:遇到非法字符就当解码失败。返回空串的判定交给调用方看 ok。
bool base64Decode(const char *text, std::string &out) {
    out.clear();
    uint32_t acc = 0;
    int bits = 0;
    for(const char *p = text; *p; ++p) {
        if(*p == '=' || *p == '\n' || *p == '\r') continue;
        const int v = b64Value(*p);
        if(v < 0) return false;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if(bits >= 8) {
            bits -= 8;
            out.push_back((char)((acc >> bits) & 0xFF));
        }
    }
    return true;
}

std::string base64Encode(const std::string &raw) {
    std::string out;
    out.reserve((raw.size() + 2) / 3 * 4);
    size_t i = 0;
    for(; i + 2 < raw.size(); i += 3) {
        const uint32_t v = ((uint8_t)raw[i] << 16) | ((uint8_t)raw[i + 1] << 8) | (uint8_t)raw[i + 2];
        out.push_back(kB64[(v >> 18) & 63]);
        out.push_back(kB64[(v >> 12) & 63]);
        out.push_back(kB64[(v >> 6) & 63]);
        out.push_back(kB64[v & 63]);
    }
    if(i + 1 == raw.size()) {
        const uint32_t v = (uint8_t)raw[i] << 16;
        out.push_back(kB64[(v >> 18) & 63]);
        out.push_back(kB64[(v >> 12) & 63]);
        out.push_back('=');
        out.push_back('=');
    } else if(i + 2 == raw.size()) {
        const uint32_t v = ((uint8_t)raw[i] << 16) | ((uint8_t)raw[i + 1] << 8);
        out.push_back(kB64[(v >> 18) & 63]);
        out.push_back(kB64[(v >> 12) & 63]);
        out.push_back(kB64[(v >> 6) & 63]);
        out.push_back('=');
    }
    return out;
}

}  // namespace

void xorTransform(std::string &data, const uint8_t *key, size_t keyLen) {
    if(!key || keyLen == 0) return;
    for(size_t i = 0; i < data.size(); ++i)
        data[i] = (char)((uint8_t)data[i] ^ key[i % keyLen]);
}

void xorTransform(std::string &data) {
    uint8_t key[kKeyLen];
    deviceKey(key);
    xorTransform(data, key, kKeyLen);
}

String obfuscateToBase64(const std::string &plaintext) {
    std::string buf = plaintext;
    xorTransform(buf);
    return base64Encode(buf);
}

std::string deobfuscateFromBase64(const char *encoded, bool *ok) {
    return deobfuscateFromBase64(encoded, 0, ok, nullptr);
}

std::string deobfuscateFromBase64(const char *encoded, size_t maxDecodedLength, bool *ok, bool *tooLong) {
    if(ok) *ok = false;
    if(tooLong) *tooLong = false;
    if(encoded == nullptr) return {};

    // 先按上限掐一遍:上游这么写是为了在解析对手可控的数据前就把内存占住的风险挡掉。
    if(maxDecodedLength > 0 && ::strlen(encoded) / 4 * 3 > maxDecodedLength) {
        if(tooLong) *tooLong = true;
        return {};
    }

    std::string out;
    if(!base64Decode(encoded, out)) return {};
    if(maxDecodedLength > 0 && out.size() > maxDecodedLength) {
        if(tooLong) *tooLong = true;
        return {};
    }
    if(ok) *ok = true;
    xorTransform(out);
    return out;
}

void selfTest() {
    const std::string plain = "typix-weread-selftest";
    bool ok = false;
    const std::string back = deobfuscateFromBase64(obfuscateToBase64(plain).c_str(), &ok);
    if(!ok || back != plain) std::fprintf(stderr, "[WR/ERR] obfuscation round-trip FAILED\n");
}

}  // namespace obfuscation
