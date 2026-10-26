#include "MD5Builder.h"

#include <openssl/evp.h>

#include <cstring>

struct MD5Builder::Impl {
    EVP_MD_CTX *ctx = nullptr;
    uint8_t digest[16] = {};
    bool done = false;
};

MD5Builder::MD5Builder() : impl(new Impl()) {}

MD5Builder::~MD5Builder() {
    if(impl->ctx) EVP_MD_CTX_free(impl->ctx);
}

void MD5Builder::begin() {
    if(impl->ctx) EVP_MD_CTX_free(impl->ctx);
    impl->ctx = EVP_MD_CTX_new();
    impl->done = false;
    ::memset(impl->digest, 0, sizeof(impl->digest));
    if(impl->ctx) EVP_DigestInit_ex(impl->ctx, EVP_md5(), nullptr);
}

void MD5Builder::add(const uint8_t *data, size_t len) {
    if(impl->ctx && data && len > 0) EVP_DigestUpdate(impl->ctx, data, len);
}

void MD5Builder::add(const char *text) {
    if(text) add((const uint8_t *)text, ::strlen(text));
}

void MD5Builder::calculate() {
    if(!impl->ctx) return;
    unsigned int len = 0;
    if(EVP_DigestFinal_ex(impl->ctx, impl->digest, &len) == 1 && len == 16) impl->done = true;
}

String MD5Builder::toString() const {
    if(!impl->done) return {};
    static const char *hex = "0123456789abcdef";
    String out;
    out.reserve(32);
    for(uint8_t byte : impl->digest) {
        out.push_back(hex[byte >> 4]);
        out.push_back(hex[byte & 0x0F]);
    }
    return out;
}
