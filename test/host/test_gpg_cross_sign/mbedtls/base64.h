// Host-test shim: the encoder of mbedtls/base64.h.
#pragma once

#include <cstddef>

int mbedtls_base64_encode(unsigned char* dst, size_t dlen, size_t* olen, const unsigned char* src, size_t slen);
