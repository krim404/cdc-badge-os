/**
 * \file AeadFake.h
 * \brief Host model of the AEAD of cdc_core/Crypto.h: the tag is HMAC-SHA-256
 *        over nonce, AAD and ciphertext, the ciphertext an XOR with key and
 *        nonce.
 *
 * Include it in one source file of a test, with CryptoFake.h somewhere in the
 * test for the HMAC. The real AES-GCM is checked by DBG CRYPTO and
 * tools/tests/test_crypto_vectors.py.
 */
#pragma once

#include "cdc_core/Crypto.h"

#include <cstring>
#include <vector>

namespace cdc::crypto {

inline void modelTag(const uint8_t* key, const uint8_t* iv, size_t ivLen, const uint8_t* aad, size_t aadLen,
                     const uint8_t* ct, size_t ctLen, uint8_t* tag) {
    std::vector<uint8_t> msg(iv, iv + ivLen);
    for (int shift = 0; shift < 32; shift += 8) msg.push_back(static_cast<uint8_t>(aadLen >> shift));
    msg.insert(msg.end(), aad, aad + aadLen);
    msg.insert(msg.end(), ct, ct + ctLen);
    uint8_t mac[SHA256_LEN];
    (void)hmac(Hash::Sha256, key, 32, msg.data(), msg.size(), mac);
    std::memcpy(tag, mac, GCM_TAG_LEN);
}

bool aesGcm256Seal(const uint8_t key[32], const uint8_t* iv, size_t ivLen, const uint8_t* aad, size_t aadLen,
                   const uint8_t* pt, size_t ptLen, uint8_t* ct, uint8_t tag[GCM_TAG_LEN]) {
    for (size_t i = 0; i < ptLen; ++i) ct[i] = pt[i] ^ key[i % 32] ^ iv[i % ivLen];
    modelTag(key, iv, ivLen, aad, aadLen, ct, ptLen, tag);
    return true;
}

bool aesGcm256Open(const uint8_t key[32], const uint8_t* iv, size_t ivLen, const uint8_t* aad, size_t aadLen,
                   const uint8_t* ct, size_t ctLen, const uint8_t tag[GCM_TAG_LEN], uint8_t* pt) {
    uint8_t expected[GCM_TAG_LEN];
    modelTag(key, iv, ivLen, aad, aadLen, ct, ctLen, expected);
    if (std::memcmp(tag, expected, sizeof(expected)) != 0) return false;
    for (size_t i = 0; i < ctLen; ++i) pt[i] = ct[i] ^ key[i % 32] ^ iv[i % ivLen];
    return true;
}

}  // namespace cdc::crypto
