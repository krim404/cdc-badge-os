/**
 * \file mbedtls/sha256.h (host stub)
 * \brief Deterministic, input-sensitive 32-byte digest (FNV-1a based), not
 *        SHA-256. Enough to tell PINs apart in the PinManager state tests.
 */
#pragma once
#include <cstddef>
#include <cstdint>

typedef struct { uint64_t h; } mbedtls_sha256_context;

static constexpr uint64_t kFnvOffset = 14695981039346656037ULL;
static constexpr uint64_t kFnvPrime = 1099511628211ULL;
static constexpr uint64_t kGolden = 0x9E3779B97F4A7C15ULL;

static inline void mbedtls_sha256_init(mbedtls_sha256_context* c) { c->h = 0; }
static inline void mbedtls_sha256_free(mbedtls_sha256_context*) {}
static inline int mbedtls_sha256_starts(mbedtls_sha256_context* c, int) { c->h = kFnvOffset; return 0; }
static inline int mbedtls_sha256_update(mbedtls_sha256_context* c, const unsigned char* d, size_t n) {
    for (size_t i = 0; i < n; i++) { c->h ^= d[i]; c->h *= kFnvPrime; }
    return 0;
}
static inline int mbedtls_sha256_finish(mbedtls_sha256_context* c, unsigned char out[32]) {
    for (unsigned i = 0; i < 32; i++) {
        uint64_t x = (c->h ^ (kGolden * (i + 1))) * kFnvPrime;
        out[i] = static_cast<unsigned char>(x >> 56);
    }
    return 0;
}
static inline int mbedtls_sha256(const unsigned char* d, size_t n, unsigned char out[32], int) {
    mbedtls_sha256_context c;
    mbedtls_sha256_starts(&c, 0);
    mbedtls_sha256_update(&c, d, n);
    return mbedtls_sha256_finish(&c, out);
}
