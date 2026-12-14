/**
 * \file mbedtls/constant_time.h (host stub)
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

static inline int mbedtls_ct_memcmp(const void* a, const void* b, size_t n) {
    const uint8_t* x = static_cast<const uint8_t*>(a);
    const uint8_t* y = static_cast<const uint8_t*>(b);
    uint8_t diff = 0;
    for (size_t i = 0; i < n; i++) diff |= static_cast<uint8_t>(x[i] ^ y[i]);
    return diff;
}
