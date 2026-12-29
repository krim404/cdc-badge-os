/**
 * \file mbedtls/x509_crt.h (host stub): reads the total length and the P-256 public key of a certificate.
 */
#pragma once
#include "mbedtls/pk.h"

struct mbedtls_x509_crt {
    mbedtls_pk_context pk;
    struct { size_t len; } raw;
};
inline void mbedtls_x509_crt_init(mbedtls_x509_crt*) {}
inline void mbedtls_x509_crt_free(mbedtls_x509_crt*) {}
inline int mbedtls_x509_crt_parse_der(mbedtls_x509_crt* crt, const unsigned char* der, size_t len) {
    static constexpr unsigned char kPoint[] = {0x03, 0x42, 0x00, 0x04};  // BIT STRING with an uncompressed point
    if (len < 4 || der[0] != 0x30 || der[1] != 0x82) return -1;
    crt->raw.len = 4 + ((static_cast<size_t>(der[2]) << 8) | der[3]);
    if (crt->raw.len > len) return -1;
    for (size_t i = 4; i + 3 + sizeof(crt->pk.point) <= crt->raw.len; i++) {
        if (memcmp(der + i, kPoint, sizeof(kPoint)) != 0) continue;
        memcpy(crt->pk.point, der + i + 3, sizeof(crt->pk.point));
        return 0;
    }
    return -1;
}
