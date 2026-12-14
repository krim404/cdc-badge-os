#pragma once
// mbedtls SHA-256 stand-in for the native host tests: records the bytes fed to
// the last context (sha_shim_input()) and outputs 32 zero bytes, so a test can
// check what a fingerprint hashes without a SHA-256 implementation.
#include <cstddef>
#include "sha_shim_input.h"

typedef struct { int unused; } mbedtls_sha256_context;

static inline void mbedtls_sha256_init(mbedtls_sha256_context*) {}
static inline void mbedtls_sha256_free(mbedtls_sha256_context*) {}
static inline int  mbedtls_sha256_starts(mbedtls_sha256_context*, int) { sha_shim_input().clear(); return 0; }
static inline int  mbedtls_sha256_update(mbedtls_sha256_context*, const unsigned char* in, size_t len) {
    sha_shim_input().append(in, len);
    return 0;
}
static inline int  mbedtls_sha256_finish(mbedtls_sha256_context*, unsigned char out[32]) {
    for (int i = 0; i < 32; ++i) out[i] = 0;
    return 0;
}
static inline int  mbedtls_sha256(const unsigned char* in, size_t len, unsigned char out[32], int) {
    sha_shim_input().clear();
    sha_shim_input().append(in, len);
    for (int i = 0; i < 32; ++i) out[i] = 0;
    return 0;
}
