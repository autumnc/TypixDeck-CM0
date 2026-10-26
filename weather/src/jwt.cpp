#include "jwt.h"

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

#include <chrono>
#include <cstdio>
#include <ctime>
#include <vector>

namespace {

// JWT 的 header/payload 是明文,值里出现引号/反斜杠会直接把 JSON 拼坏。kid 这类
// 值正常都是字母数字,但还是按规矩转义 —— 拼错一个字整个 token 就废了,
// 而报错信息只会说「认证失败」,很难查。
std::string json_escape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 2);
    for(unsigned char c : s) {
        switch(c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if(c < 0x20) {
                char buf[8];
                snprintf(buf, sizeof buf, "\\u%04x", c);
                out += buf;
            } else {
                out += (char)c;
            }
        }
    }
    return out;
}

}  // namespace

long long now_unix() {
    return (long long)time(nullptr);
}

std::string base64url(const unsigned char *data, size_t len) {
    if(len == 0) return {};
    // EVP_EncodeBlock 出的是标准 base64(带 = 填充),再换成 URL 安全的字母表。
    std::vector<unsigned char> buf(4 * (len / 3 + 1) + 4);
    const int n = EVP_EncodeBlock(buf.data(), data, (int)len);
    if(n <= 0) return {};
    std::string out;
    out.reserve((size_t)n);
    for(int i = 0; i < n; ++i) {
        const char c = (char)buf[(size_t)i];
        if(c == '=') break;          // 无填充
        if(c == '+') out += '-';
        else if(c == '/') out += '_';
        else out += c;
    }
    return out;
}

std::string base64url(const std::string &data) {
    return base64url(reinterpret_cast<const unsigned char *>(data.data()), data.size());
}

bool jwt_load_key(const std::string &path, std::string *pem, std::string *err) {
    FILE *f = fopen(path.c_str(), "rb");
    if(!f) {
        if(err) *err = "打不开私钥文件:" + path;
        return false;
    }
    std::string buf;
    char chunk[4096];
    size_t n;
    while((n = fread(chunk, 1, sizeof chunk, f)) > 0) buf.append(chunk, n);
    const bool bad = ferror(f) != 0;
    fclose(f);
    if(bad) {
        if(err) *err = "读私钥失败:" + path;
        return false;
    }
    if(buf.find("PRIVATE KEY") == std::string::npos) {
        if(err) *err = "私钥文件里没有 PRIVATE KEY 段:" + path;
        return false;
    }
    *pem = std::move(buf);
    return true;
}

std::string jwt_sign(const std::string &private_key_pem, const std::string &kid,
                     const std::string &developer_id, const std::string &project_id,
                     long long now, int lifetime_seconds, std::string *err) {
    auto fail = [&](const char *what) -> std::string {
        if(err) *err = what;
        return {};
    };

    if(private_key_pem.empty()) return fail("私钥为空");
    if(kid.empty() || developer_id.empty() || project_id.empty())
        return fail("JWT 参数不全(需要凭据 ID / 开发者 ID / 项目 ID)");

    // ---- header / payload ----
    // 字段顺序照官方文档:header 是 alg,kid;payload 是 iss,sub,iat,exp。
    const std::string header =
        "{\"alg\":\"EdDSA\",\"kid\":\"" + json_escape(kid) + "\"}";
    // iat 往前 30 秒是官方建议,防两端时钟偏差;exp 官方上限 24 小时。
    const long long iat = now - 30;
    const long long exp = iat + (lifetime_seconds > 0 ? lifetime_seconds : 3600);
    const std::string payload = "{\"iss\":\"" + json_escape(developer_id) +
                                "\",\"sub\":\"" + json_escape(project_id) +
                                "\",\"iat\":" + std::to_string(iat) +
                                ",\"exp\":" + std::to_string(exp) + "}";

    const std::string signing_input = base64url(header) + "." + base64url(payload);

    // ---- Ed25519 签名 ----
    BIO *bio = BIO_new_mem_buf(private_key_pem.data(), (int)private_key_pem.size());
    if(!bio) return fail("BIO_new_mem_buf 失败");
    EVP_PKEY *pkey = PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);
    if(!pkey) return fail("解析私钥失败(不是 Ed25519 PEM?)");

    // Ed25519 只支持 one-shot 的 EVP_DigestSign,不能 Update/Final 分步。
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    std::string token;
    do {
        if(!ctx) {
            if(err) *err = "EVP_MD_CTX_new 失败";
            break;
        }
        if(EVP_DigestSignInit(ctx, nullptr, nullptr, nullptr, pkey) != 1) {
            if(err) *err = "EVP_DigestSignInit 失败(私钥不是 Ed25519?)";
            break;
        }
        size_t siglen = 0;
        if(EVP_DigestSign(ctx, nullptr, &siglen,
                          reinterpret_cast<const unsigned char *>(signing_input.data()),
                          signing_input.size()) != 1) {
            if(err) *err = "EVP_DigestSign(取长度)失败";
            break;
        }
        std::vector<unsigned char> sig(siglen);
        if(EVP_DigestSign(ctx, sig.data(), &siglen,
                          reinterpret_cast<const unsigned char *>(signing_input.data()),
                          signing_input.size()) != 1) {
            if(err) *err = "EVP_DigestSign 失败";
            break;
        }
        token = signing_input + "." + base64url(sig.data(), siglen);
    } while(false);

    if(ctx) EVP_MD_CTX_free(ctx);
    EVP_PKEY_free(pkey);
    return token;
}
