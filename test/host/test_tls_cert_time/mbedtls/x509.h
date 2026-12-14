/**
 * \file mbedtls/x509.h (host stub)
 * \brief The mbedTLS certificate verification flags the test uses, with their mbedTLS values.
 */
#pragma once

#define MBEDTLS_X509_BADCERT_EXPIRED     0x01
#define MBEDTLS_X509_BADCERT_CN_MISMATCH 0x04
#define MBEDTLS_X509_BADCERT_NOT_TRUSTED 0x08
#define MBEDTLS_X509_BADCERT_FUTURE      0x0200
#define MBEDTLS_X509_BADCERT_BAD_MD      0x4000
