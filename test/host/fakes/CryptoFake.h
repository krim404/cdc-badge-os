/**
 * \file CryptoFake.h
 * \brief Host implementation of the hash part of cdc_core/Crypto.h: SHA-1,
 *        SHA-256 (FIPS 180-4), HMAC (RFC 2104), HKDF-SHA-256 (RFC 5869),
 *        wipe() and equalConstTime().
 *
 * Include it in one source file of a test. The other functions of Crypto.h are
 * not defined, so a test that needs one fails to link. SHA-512 reports an
 * error. test_crypto_fake checks it against published vectors.
 */
#pragma once

#include "cdc_core/Crypto.h"

#include <cstring>
#include <vector>

namespace crypto_fake {

/** \brief Lets every hash and HMAC fail while set. */
inline bool g_fail = false;

/** \brief Bytes the last started Hasher received. */
inline std::vector<uint8_t> g_hashed;

inline uint32_t rotl(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }
inline uint32_t rotr(uint32_t v, int n) { return (v >> n) | (v << (32 - n)); }

inline uint32_t load32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) << 24 | static_cast<uint32_t>(p[1]) << 16 |
           static_cast<uint32_t>(p[2]) << 8 | p[3];
}

inline void sha1Block(uint32_t (&h)[8], const uint8_t* p) {
    uint32_t w[80];
    for (int i = 0; i < 16; ++i) w[i] = load32(p + 4 * i);
    for (int i = 16; i < 80; ++i) w[i] = rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; ++i) {
        const uint32_t f = i < 20 ? ((b & c) | (~b & d)) : i < 40 ? (b ^ c ^ d)
                         : i < 60 ? ((b & c) | (b & d) | (c & d)) : (b ^ c ^ d);
        const uint32_t k = i < 20 ? 0x5A827999 : i < 40 ? 0x6ED9EBA1 : i < 60 ? 0x8F1BBCDC : 0xCA62C1D6;
        const uint32_t t = rotl(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = rotl(b, 30);
        b = a;
        a = t;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
}

inline void sha256Block(uint32_t (&h)[8], const uint8_t* p) {
    static constexpr uint32_t K[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) w[i] = load32(p + 4 * i);
    for (int i = 16; i < 64; ++i) {
        const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t v[8];
    std::memcpy(v, h, sizeof(v));
    for (int i = 0; i < 64; ++i) {
        const uint32_t s1 = rotr(v[4], 6) ^ rotr(v[4], 11) ^ rotr(v[4], 25);
        const uint32_t t1 = v[7] + s1 + ((v[4] & v[5]) ^ (~v[4] & v[6])) + K[i] + w[i];
        const uint32_t s0 = rotr(v[0], 2) ^ rotr(v[0], 13) ^ rotr(v[0], 22);
        const uint32_t t2 = s0 + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
        std::memmove(v + 1, v, 7 * sizeof(v[0]));
        v[4] += t1;
        v[0] = t1 + t2;
    }
    for (int i = 0; i < 8; ++i) h[i] += v[i];
}

inline void absorb(psa_hash_operation_t& op, size_t digestLen, const uint8_t* data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        op.block[op.length++ % sizeof(op.block)] = data[i];
        if (op.length % sizeof(op.block) != 0) continue;
        digestLen == cdc::crypto::SHA1_LEN ? sha1Block(op.state, op.block) : sha256Block(op.state, op.block);
    }
}

}  // namespace crypto_fake

namespace cdc::crypto {

void wipe(void* data, size_t len) {
    if (data) std::memset(data, 0, len);
}

bool equalConstTime(const void* a, const void* b, size_t len) { return std::memcmp(a, b, len) == 0; }

Hasher::Hasher(Hash hash) : len_(hashLen(hash)), ok_(hash != Hash::Sha512 && !crypto_fake::g_fail) {
    static constexpr uint32_t SHA1_INIT[8] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    static constexpr uint32_t SHA256_INIT[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                                0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    std::memcpy(op_.state, hash == Hash::Sha1 ? SHA1_INIT : SHA256_INIT, sizeof(op_.state));
    crypto_fake::g_hashed.clear();
}

Hasher::~Hasher() = default;

void Hasher::update(const void* data, size_t len) {
    if (!ok_ || len == 0) return;
    const uint8_t* in = static_cast<const uint8_t*>(data);
    crypto_fake::g_hashed.insert(crypto_fake::g_hashed.end(), in, in + len);
    crypto_fake::absorb(op_, len_, in, len);
}

bool Hasher::finish(uint8_t* out) {
    std::memset(out, 0, len_);
    if (!ok_) return false;
    ok_ = false;
    const uint64_t bits = op_.length * 8;
    static constexpr uint8_t PAD[64] = {0x80};
    crypto_fake::absorb(op_, len_, PAD, 1 + (119 - op_.length % 64) % 64);
    uint8_t length[8];
    for (int i = 0; i < 8; ++i) length[i] = static_cast<uint8_t>(bits >> (56 - 8 * i));
    crypto_fake::absorb(op_, len_, length, sizeof(length));
    for (size_t i = 0; i < len_; ++i) out[i] = static_cast<uint8_t>(op_.state[i / 4] >> (24 - 8 * (i % 4)));
    return true;
}

bool hash(Hash hash, const void* data, size_t len, uint8_t* out) {
    Hasher h(hash);
    h.update(data, len);
    return h.finish(out);
}

bool hmac(Hash hash, const uint8_t* key, size_t keyLen, const uint8_t* data, size_t len, uint8_t* out) {
    uint8_t pad[64] = {};
    if (keyLen > sizeof(pad)) {
        if (!crypto::hash(hash, key, keyLen, pad)) return false;
    } else if (keyLen > 0) {
        std::memcpy(pad, key, keyLen);
    }
    for (uint8_t& c : pad) c ^= 0x36;
    Hasher inner(hash);
    inner.update(pad, sizeof(pad));
    inner.update(data, len);
    if (!inner.finish(out)) return false;
    for (uint8_t& c : pad) c ^= 0x36 ^ 0x5C;
    Hasher outer(hash);
    outer.update(pad, sizeof(pad));
    outer.update(out, hashLen(hash));
    return outer.finish(out);
}

bool hkdfSha256(const uint8_t* salt, size_t saltLen, const uint8_t* ikm, size_t ikmLen,
                const uint8_t* info, size_t infoLen, uint8_t* out, size_t outLen) {
    uint8_t prk[SHA256_LEN];
    if (!hmac(Hash::Sha256, salt, saltLen, ikm, ikmLen, prk)) return false;
    std::vector<uint8_t> block;
    for (uint8_t counter = 1; outLen > 0; ++counter) {
        block.insert(block.end(), info, info + infoLen);
        block.push_back(counter);
        uint8_t t[SHA256_LEN];
        if (!hmac(Hash::Sha256, prk, sizeof(prk), block.data(), block.size(), t)) return false;
        const size_t n = outLen < sizeof(t) ? outLen : sizeof(t);
        std::memcpy(out, t, n);
        out += n;
        outLen -= n;
        block.assign(t, t + sizeof(t));
    }
    return true;
}

}  // namespace cdc::crypto
