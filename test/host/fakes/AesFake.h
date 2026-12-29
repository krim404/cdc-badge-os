/**
 * \file AesFake.h
 * \brief Host implementation of crypto::aesEncryptBlock() of cdc_core/Crypto.h
 *        for 16-byte keys (FIPS 197).
 *
 * Include it in one source file of a test.
 */
#pragma once

#include "cdc_core/Crypto.h"

#include <cstring>

namespace aes_fake {

inline uint8_t xtime(uint8_t v) { return static_cast<uint8_t>((v << 1) ^ (v & 0x80 ? 0x1B : 0)); }

inline uint8_t mul(uint8_t a, uint8_t b) {
    uint8_t r = 0;
    for (; b; b >>= 1, a = xtime(a)) {
        if (b & 1) r ^= a;
    }
    return r;
}

/** \brief S-box: the inverse in GF(2^8) and the affine map. */
inline uint8_t sbox(uint8_t v) {
    uint8_t inv = 1;
    for (int i = 0; i < 254; ++i) inv = mul(inv, v);
    uint8_t r = 0x63;
    for (int i = 0; i < 5; ++i) r ^= static_cast<uint8_t>((inv << i) | (inv >> (8 - i)));
    return r;
}

}  // namespace aes_fake

namespace cdc::crypto {

bool aesEncryptBlock(const uint8_t* key, size_t keyLen, const uint8_t in[AES_BLOCK_LEN], uint8_t out[AES_BLOCK_LEN]) {
    using namespace aes_fake;
    if (keyLen != 16) return false;
    uint8_t rk[176];
    std::memcpy(rk, key, 16);
    uint8_t rcon = 1;
    for (int i = 16; i < 176; i += 4) {
        uint8_t t[4];
        std::memcpy(t, rk + i - 4, 4);
        if (i % 16 == 0) {
            const uint8_t first = t[0];
            t[0] = static_cast<uint8_t>(sbox(t[1]) ^ rcon);
            t[1] = sbox(t[2]);
            t[2] = sbox(t[3]);
            t[3] = sbox(first);
            rcon = xtime(rcon);
        }
        for (int j = 0; j < 4; ++j) rk[i + j] = rk[i - 16 + j] ^ t[j];
    }
    uint8_t s[16];
    for (int i = 0; i < 16; ++i) s[i] = in[i] ^ rk[i];
    for (int round = 1; round <= 10; ++round) {
        uint8_t t[16];
        for (int i = 0; i < 16; ++i) t[i] = sbox(s[(i + 4 * (i % 4)) % 16]);
        for (int c = 0; c < 4; ++c) {
            const uint8_t* a = t + 4 * c;
            for (int r = 0; r < 4; ++r) {
                const uint8_t mixed = static_cast<uint8_t>(xtime(a[r]) ^ xtime(a[(r + 1) % 4]) ^ a[(r + 1) % 4] ^
                                                           a[(r + 2) % 4] ^ a[(r + 3) % 4]);
                s[4 * c + r] = (round < 10 ? mixed : a[r]) ^ rk[16 * round + 4 * c + r];
            }
        }
    }
    std::memcpy(out, s, 16);
    return true;
}

}  // namespace cdc::crypto
