/**
 * \file mbedtls/md.h (host stub)
 * \brief Keyed digest over key || input with the stub digest of sha256.h,
 *        not HMAC. Enough to bind a verifier to the device secret in tests.
 */
#pragma once
#include <cstddef>
#include "mbedtls/sha256.h"

typedef enum { MBEDTLS_MD_SHA256 = 9 } mbedtls_md_type_t;
typedef struct { int type; } mbedtls_md_info_t;

static inline const mbedtls_md_info_t* mbedtls_md_info_from_type(mbedtls_md_type_t t) {
    static const mbedtls_md_info_t info = {t};
    return &info;
}

static inline int mbedtls_md_hmac(const mbedtls_md_info_t*, const unsigned char* key, size_t keylen,
                                  const unsigned char* input, size_t ilen, unsigned char* output) {
    mbedtls_sha256_context c;
    mbedtls_sha256_starts(&c, 0);
    mbedtls_sha256_update(&c, key, keylen);
    mbedtls_sha256_update(&c, input, ilen);
    return mbedtls_sha256_finish(&c, output);
}
