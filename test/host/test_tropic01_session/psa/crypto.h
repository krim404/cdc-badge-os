/**
 * \file psa/crypto.h (host stub)
 * \brief The PSA names Tropic01Element.cpp and libtropic_mbedtls_v4.h use.
 */
#pragma once
#include <cstddef>
#include <cstdint>

typedef int32_t psa_status_t;
typedef uint32_t psa_key_id_t;
typedef uint32_t psa_algorithm_t;
typedef struct { uint32_t opaque; } psa_hash_operation_t;

#define PSA_SUCCESS ((psa_status_t)0)
#define PSA_ERROR_BAD_STATE ((psa_status_t)-137)
#define PSA_ALG_SHA_256 ((psa_algorithm_t)0x02000009)

psa_status_t psa_crypto_init(void);
psa_status_t psa_hash_compute(psa_algorithm_t alg, const uint8_t* input, size_t input_length,
                              uint8_t* hash, size_t hash_size, size_t* hash_length);
