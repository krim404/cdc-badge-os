/**
 * \file ScpCryptoModel.h
 * \brief Host model of the ciphers and curves behind SCP03, SCP11 and YubiHSM
 *        Auth: every function depends on all of its inputs as the real one
 *        does, and both sides of a key agreement get the same secret.
 *
 * Include it with CryptoFake.h in one source file of a test. The real
 * algorithms are checked by tools/tests/test_crypto_vectors.py and
 * tools/tests/test_secure_channel.py.
 */
#pragma once

#include "CryptoFake.h"

#include <algorithm>

namespace scp_model {

/// Prime 2^61 - 1; the group of the key agreement.
inline constexpr uint64_t PRIME = (uint64_t{1} << 61) - 1;

inline uint64_t power(uint64_t base, uint64_t exponent) {
    unsigned __int128 result = 1;
    for (unsigned __int128 b = base % PRIME; exponent; exponent >>= 1, b = b * b % PRIME) {
        if (exponent & 1) result = result * b % PRIME;
    }
    return static_cast<uint64_t>(result);
}

inline uint64_t exponentOf(const uint8_t* scalar) {
    uint8_t digest[cdc::crypto::SHA256_LEN];
    (void)cdc::crypto::sha256(scalar, 32, digest);
    uint64_t e = 0;
    std::memcpy(&e, digest, sizeof(e));
    return e;
}

/** \brief Bytes that depend on both inputs. */
inline void mix(const uint8_t* a, size_t aLen, const uint8_t* b, size_t bLen, uint8_t* out, size_t len) {
    std::vector<uint8_t> in(a, a + aLen);
    in.insert(in.end(), b, b + bLen);
    in.push_back(0);
    for (size_t done = 0; done < len; done += cdc::crypto::SHA256_LEN, ++in.back()) {
        uint8_t block[cdc::crypto::SHA256_LEN];
        (void)cdc::crypto::sha256(in.data(), in.size(), block);
        std::memcpy(out + done, block, std::min(len - done, sizeof(block)));
    }
}

/** \brief A point: 04, the group element, and a check value that stands in for the curve equation. */
inline void encodePoint(uint64_t element, uint8_t* out) {
    out[0] = 0x04;
    uint8_t e[8];
    std::memcpy(e, &element, sizeof(e));
    std::memcpy(out + 1, e, sizeof(e));
    mix(e, sizeof(e), nullptr, 0, out + 9, cdc::crypto::P256_POINT_LEN - 9);
}

inline bool decodePoint(const uint8_t* point, uint64_t* element) {
    std::memcpy(element, point + 1, sizeof(*element));
    uint8_t expected[cdc::crypto::P256_POINT_LEN];
    encodePoint(*element, expected);
    return std::memcmp(expected, point, sizeof(expected)) == 0;
}

/** \brief XOR with a key stream of key, IV and position. */
inline void stream(const uint8_t* key, size_t keyLen, const uint8_t* iv, const uint8_t* in, size_t len, uint8_t* out) {
    std::vector<uint8_t> pad(len);
    mix(key, keyLen, iv, cdc::crypto::AES_BLOCK_LEN, pad.data(), len);
    for (size_t i = 0; i < len; ++i) out[i] = in[i] ^ pad[i];
}

}  // namespace scp_model

namespace cdc::crypto {

bool aesCmac(const uint8_t* key, size_t keyLen, const uint8_t* data, size_t len, uint8_t* mac) {
    uint8_t full[SHA256_LEN];
    if (!hmac(Hash::Sha256, key, keyLen, data, len, full)) return false;
    std::memcpy(mac, full, AES_BLOCK_LEN);
    return true;
}

bool aesCbcEncrypt(const uint8_t* key, size_t keyLen, const uint8_t* iv, const uint8_t* in, size_t len, uint8_t* out) {
    if (len % AES_BLOCK_LEN != 0) return false;
    scp_model::stream(key, keyLen, iv, in, len, out);
    return true;
}
bool aesCbcDecrypt(const uint8_t* key, size_t keyLen, const uint8_t* iv, const uint8_t* in, size_t len, uint8_t* out) {
    return aesCbcEncrypt(key, keyLen, iv, in, len, out);
}
bool aesEncryptBlock(const uint8_t* key, size_t keyLen, const uint8_t* in, uint8_t* out) {
    scp_model::mix(key, keyLen, in, AES_BLOCK_LEN, out, AES_BLOCK_LEN);
    return true;
}

bool x963KdfSha256(const uint8_t* secret, size_t secretLen, const uint8_t* info, size_t infoLen, uint8_t* out,
                   size_t outLen) {
    scp_model::mix(secret, secretLen, info, infoLen, out, outLen);
    return true;
}

bool p256ValidScalar(const uint8_t* scalar) {
    return std::any_of(scalar, scalar + P256_SCALAR_LEN, [](uint8_t b) { return b != 0; }) && scalar[0] != 0xFF;
}
bool p256ValidPoint(const uint8_t* point) {
    uint64_t element = 0;
    return scp_model::decodePoint(point, &element);
}
bool p256PublicKey(const uint8_t* scalar, uint8_t* point) {
    if (!p256ValidScalar(scalar)) return false;
    scp_model::encodePoint(scp_model::power(3, scp_model::exponentOf(scalar)), point);
    return true;
}
bool p256Generate(RandomFn random, uint8_t* scalar, uint8_t* point) {
    if (!random(scalar, P256_SCALAR_LEN)) return false;
    scalar[0] &= 0x7F;
    return p256PublicKey(scalar, point);
}
bool p256Ecdh(const uint8_t* scalar, const uint8_t* peer, uint8_t* sharedX) {
    uint64_t element = 0;
    if (!p256ValidScalar(scalar) || !scp_model::decodePoint(peer, &element)) return false;
    element = scp_model::power(element, scp_model::exponentOf(scalar));
    scp_model::mix(reinterpret_cast<const uint8_t*>(&element), sizeof(element), nullptr, 0, sharedX, P256_SCALAR_LEN);
    return true;
}
/// The signature is a function of the public key and the digest.
bool p256Sign(const uint8_t* scalar, const uint8_t* digest, uint8_t* sig) {
    uint8_t point[P256_POINT_LEN];
    if (!p256PublicKey(scalar, point)) return false;
    scp_model::mix(point, sizeof(point), digest, SHA256_LEN, sig, P256_SIG_LEN);
    return true;
}
bool p256Verify(const uint8_t* point, const uint8_t* digest, size_t digestLen, const uint8_t* sig) {
    uint8_t expected[P256_SIG_LEN];
    scp_model::mix(point, P256_POINT_LEN, digest, digestLen, expected, sizeof(expected));
    return std::memcmp(expected, sig, sizeof(expected)) == 0;
}

}  // namespace cdc::crypto
