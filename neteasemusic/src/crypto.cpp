#include "crypto.h"

#include <openssl/bn.h>
#include <openssl/evp.h>

#include <algorithm>
#include <memory>
#include <vector>

namespace {

// 四个常量原样照抄 Go 版 (api.go)。改任何一个服务器都会拒掉。
constexpr const char *kPresetKey = "0CoJUm6Qyw8W8jud";
constexpr const char *kIV = "0102030405060708";
constexpr const char *kSecretKey = "FFFFFFFFFFFFFFFF";
constexpr const char *kPubExp = "010001";
constexpr const char *kModulus =
    "00e0b509f6259df8642dbc35662901477df22677ec152b5ff68ace615bb7b725152b3ab17a876aea8a5aa76d2e417629"
    "ec4ee341f56135fccf695280104e0312ecbda92557c93870114af6c9d05c4f7f0c3685b7a46bee255932575cce10b4"
    "24d813cfe4875d3e82047b97ddef52741d546b8e289dc6935b3ece0462db0a22b8e7";

std::string base64_encode(const unsigned char *data, size_t len) {
    std::string out(4 * ((len + 2) / 3) + 1, '\0');
    const int n = EVP_EncodeBlock((unsigned char *)out.data(), data, (int)len);
    if(n <= 0) return std::string();
    out.resize((size_t)n);
    return out;
}

// AES-128-CBC + PKCS#7 填充。EVP 的默认填充就是 PKCS#7,和 Go 版手写的那段等价。
bool aes_cbc_encrypt(const std::string &plain, const char *key, std::string &out) {
    std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> ctx(EVP_CIPHER_CTX_new(),
                                                                       EVP_CIPHER_CTX_free);
    if(!ctx) return false;

    // 密文最长是明文的下一块,再宽一点无所谓 —— 最后按实际长度 resize。
    std::vector<unsigned char> buf(plain.size() + 32);
    int first = 0;
    int final = 0;
    if(EVP_EncryptInit_ex(ctx.get(), EVP_aes_128_cbc(), nullptr, (const unsigned char *)key,
                          (const unsigned char *)kIV) != 1)
        return false;
    if(EVP_EncryptUpdate(ctx.get(), buf.data(), &first, (const unsigned char *)plain.data(),
                         (int)plain.size()) != 1)
        return false;
    if(EVP_EncryptFinal_ex(ctx.get(), buf.data() + first, &final) != 1) return false;
    buf.resize((size_t)(first + final));
    out = base64_encode(buf.data(), buf.size());
    return !out.empty();
}

// RSA:把秘钥字节翻转后当大端整数做 modpow,结果按 16 进制左补 0 到 256 位。
// 秘钥是 "FFFFFFFFFFFFFFFF",翻转看着没变,但这个翻转是协议的一部分,不能省。
std::string rsa_encrypt_secret_key() {
    std::string reversed(kSecretKey);
    std::reverse(reversed.begin(), reversed.end());

    std::unique_ptr<BIGNUM, decltype(&BN_free)> value(
        BN_bin2bn((const unsigned char *)reversed.data(), (int)reversed.size(), nullptr), BN_free);
    std::unique_ptr<BIGNUM, decltype(&BN_free)> exp(nullptr, BN_free);
    std::unique_ptr<BIGNUM, decltype(&BN_free)> mod(nullptr, BN_free);
    std::unique_ptr<BIGNUM, decltype(&BN_free)> result(BN_new(), BN_free);
    std::unique_ptr<BN_CTX, decltype(&BN_CTX_free)> ctx(BN_CTX_new(), BN_CTX_free);
    if(!value || !result || !ctx) return std::string();

    BIGNUM *exp_raw = nullptr;
    BIGNUM *mod_raw = nullptr;
    if(BN_hex2bn(&exp_raw, kPubExp) == 0 || BN_hex2bn(&mod_raw, kModulus) == 0) {
        BN_free(exp_raw);
        BN_free(mod_raw);
        return std::string();
    }
    exp.reset(exp_raw);
    mod.reset(mod_raw);
    if(BN_mod_exp(result.get(), value.get(), exp.get(), mod.get(), ctx.get()) != 1)
        return std::string();

    // 用 BN_bn2bin 自己转十六进制,不走 BN_bn2hex —— 后者返回的是 OPENSSL_malloc 的
    // 缓冲,而 OpenSSL 3.6 里 OPENSSL_free 是个函数式宏,拿不到函数指针,没法交给
    // unique_ptr 管。自己转还顺带绕开了大小写和补零那些细节。
    static const char *kHexDigits = "0123456789abcdef";
    std::string digits;
    const int bytes = BN_num_bytes(result.get());
    if(bytes > 0) {
        std::vector<unsigned char> buf((size_t)bytes);
        BN_bn2bin(result.get(), buf.data());
        digits.reserve((size_t)bytes * 2);
        // Go 的 Text(16) 给的是小写,这里跟着小写。
        for(unsigned char b : buf) {
            digits += kHexDigits[b >> 4];
            digits += kHexDigits[b & 0x0f];
        }
    }
    if(digits.size() >= 256) return digits;
    return std::string(256 - digits.size(), '0') + digits;
}

}  // namespace

bool weapi_encrypt(const std::string &payload, std::string &params, std::string &enc_sec_key) {
    std::string first;
    if(!aes_cbc_encrypt(payload, kPresetKey, first)) return false;
    // 第二层的输入是**第一次的 base64 字符串**,不是原始密文。
    if(!aes_cbc_encrypt(first, kSecretKey, params)) return false;
    enc_sec_key = rsa_encrypt_secret_key();
    return !enc_sec_key.empty();
}
