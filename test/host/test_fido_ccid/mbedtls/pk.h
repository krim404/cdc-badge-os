/**
 * \file mbedtls/pk.h (host stub): a P-256 public key.
 */
#pragma once
#include <cstddef>
#include <cstring>

struct mbedtls_pk_context {
    unsigned char point[65];
};
/** \brief Writes the point at the end of the buffer, where the DER of the real function ends with it. */
inline int mbedtls_pk_write_pubkey_der(const mbedtls_pk_context* pk, unsigned char* buf, size_t size) {
    memcpy(buf + size - sizeof(pk->point), pk->point, sizeof(pk->point));
    return sizeof(pk->point);
}
