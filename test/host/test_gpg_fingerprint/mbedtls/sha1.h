#pragma once
// mbedtls SHA-1 stand-in for the native host tests: records the bytes fed to
// the last context (sha_shim_input()) and outputs 20 zero bytes, so a test can
// check what a fingerprint hashes without a SHA-1 implementation.
#include <cstddef>
#include "sha_shim_input.h"

typedef struct { int unused; } mbedtls_sha1_context;

static inline void mbedtls_sha1_init(mbedtls_sha1_context*) {}
static inline void mbedtls_sha1_free(mbedtls_sha1_context*) {}
static inline int  mbedtls_sha1_starts(mbedtls_sha1_context*) { sha_shim_input().clear(); return 0; }
static inline int  mbedtls_sha1_update(mbedtls_sha1_context*, const unsigned char* in, size_t len) {
    sha_shim_input().append(in, len);
    return 0;
}
static inline int  mbedtls_sha1_finish(mbedtls_sha1_context*, unsigned char out[20]) {
    for (int i = 0; i < 20; ++i) out[i] = 0;
    return 0;
}
