#pragma once
// mbedtls SHA-256 stand-in for the native host tests: a position-weighted byte
// sum spread over 32 bytes, so a test can compute the digest a byte sequence
// gets (shimDigest()) without a SHA-256 implementation.
#include <cstddef>
#include <cstdint>

typedef struct {
    unsigned char sum[32];
    size_t pos;
} mbedtls_sha256_context;

static inline void mbedtls_sha256_init(mbedtls_sha256_context* c) {
    for (int i = 0; i < 32; ++i) c->sum[i] = 0;
    c->pos = 0;
}
static inline void mbedtls_sha256_free(mbedtls_sha256_context*) {}
static inline int mbedtls_sha256_starts(mbedtls_sha256_context* c, int) {
    mbedtls_sha256_init(c);
    return 0;
}
static inline int mbedtls_sha256_update(mbedtls_sha256_context* c, const unsigned char* in, size_t len) {
    for (size_t i = 0; i < len; ++i, ++c->pos) {
        c->sum[c->pos % 32] = static_cast<unsigned char>(c->sum[c->pos % 32] + in[i] * (c->pos + 1));
    }
    return 0;
}
static inline int mbedtls_sha256_finish(mbedtls_sha256_context* c, unsigned char out[32]) {
    for (int i = 0; i < 32; ++i) out[i] = c->sum[i];
    return 0;
}
