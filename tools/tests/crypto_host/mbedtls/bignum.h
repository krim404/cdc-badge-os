// Stand-in for the port header of ESP-IDF, which adds hardware functions only.
#pragma once
#define MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS
#include <mbedtls/private/bignum.h>
