/**
 * \file mbedtls/platform_util.h (host stub)
 */
#pragma once
#include <cstddef>
#include <cstring>

static inline void mbedtls_platform_zeroize(void* buf, size_t len) { std::memset(buf, 0, len); }
