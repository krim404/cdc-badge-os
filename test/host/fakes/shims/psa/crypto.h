/**
 * \file psa/crypto.h (host stub)
 * \brief The PSA hash operation cdc_core/Crypto.h holds, with the SHA-1 and
 *        SHA-256 state of ../../CryptoFake.h.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t state[8];
    uint64_t length;    // bytes hashed so far
    uint8_t block[64];
} psa_hash_operation_t;

#define PSA_HASH_OPERATION_INIT {}
