#pragma once

// 上游直接用 ESP-IDF 带的 mbedtls(见 WeReadClient.cpp 的 sha256Hex)。这边用
// OpenSSL 顶上同一组函数名,调用点一个字不用改。
//
// 只实现那一处用到的五个:init/starts/update/finish/free。

#include <openssl/evp.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

typedef struct {
    EVP_MD_CTX *ctx;
    int is224;
} mbedtls_sha256_context;

inline void mbedtls_sha256_init(mbedtls_sha256_context *ctx) {
    if(!ctx) return;
    ctx->ctx = EVP_MD_CTX_new();
    ctx->is224 = 0;
}

inline void mbedtls_sha256_free(mbedtls_sha256_context *ctx) {
    if(!ctx || !ctx->ctx) return;
    EVP_MD_CTX_free(ctx->ctx);
    ctx->ctx = nullptr;
}

// 返回 0 表示成功 —— 和 mbedtls 的约定一致。
inline int mbedtls_sha256_starts(mbedtls_sha256_context *ctx, int is224) {
    if(!ctx || !ctx->ctx) return -1;
    ctx->is224 = is224 ? 1 : 0;
    const EVP_MD *md = is224 ? EVP_sha224() : EVP_sha256();
    return EVP_DigestInit_ex(ctx->ctx, md, nullptr) == 1 ? 0 : -1;
}

inline int mbedtls_sha256_update(mbedtls_sha256_context *ctx, const uint8_t *input, size_t ilen) {
    if(!ctx || !ctx->ctx || !input) return -1;
    return EVP_DigestUpdate(ctx->ctx, input, ilen) == 1 ? 0 : -1;
}

inline int mbedtls_sha256_finish(mbedtls_sha256_context *ctx, uint8_t output[32]) {
    if(!ctx || !ctx->ctx || !output) return -1;
    unsigned int len = 0;
    if(EVP_DigestFinal_ex(ctx->ctx, output, &len) != 1) return -1;
    return len == (ctx->is224 ? 28u : 32u) ? 0 : -1;
}
