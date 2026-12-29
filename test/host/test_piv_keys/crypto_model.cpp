/**
 * \file
 * \brief Model of the key arithmetic: a public key is a hash of the private
 *        one, a signature or shared secret a hash of both inputs. The real
 *        functions are checked by tools/tests/test_crypto_vectors.py.
 */

#include "../fakes/AeadFake.h"
#include "../fakes/CryptoFake.h"
#include "cdc_core/Rsa.h"

#include <algorithm>
#include <vector>

namespace cdc::crypto {
namespace {

using Bytes = std::vector<uint8_t>;

/** \brief \p len bytes that depend on both inputs. */
void mix(const uint8_t* a, size_t aLen, const uint8_t* b, size_t bLen, uint8_t* out, size_t len) {
    Bytes in(a, a + aLen);
    in.insert(in.end(), b, b + bLen);
    in.push_back(0);
    for (size_t done = 0; done < len; done += SHA256_LEN, ++in.back()) {
        uint8_t block[SHA256_LEN];
        (void)sha256(in.data(), in.size(), block);
        std::memcpy(out + done, block, std::min(len - done, sizeof(block)));
    }
}

/** \brief Refuses 0 and values from FF FF on, as a curve does near its order. */
bool validScalar(const uint8_t* scalar, size_t len) {
    return std::any_of(scalar, scalar + len, [](uint8_t b) { return b != 0; }) && (scalar[0] != 0xFF || scalar[1] != 0xFF);
}

bool point(const uint8_t* scalar, size_t len, uint8_t* out) {
    if (!validScalar(scalar, len)) return false;
    out[0] = 0x04;
    mix(scalar, len, nullptr, 0, out + 1, 2 * len);
    return true;
}

bool generate(RandomFn random, uint8_t* scalar, size_t len, uint8_t* out) {
    return random(scalar, len) && point(scalar, len, out);
}

}  // namespace

bool p256PublicKey(const uint8_t* k, uint8_t* p) { return point(k, 32, p); }
bool p384PublicKey(const uint8_t* k, uint8_t* p) { return point(k, 48, p); }
bool p256Generate(RandomFn random, uint8_t* k, uint8_t* p) { return generate(random, k, 32, p); }
bool p384Generate(RandomFn random, uint8_t* k, uint8_t* p) { return generate(random, k, 48, p); }
bool p256Sign(const uint8_t* k, const uint8_t* digest, uint8_t* sig) { mix(k, 32, digest, 32, sig, 64); return true; }
bool p384Sign(const uint8_t* k, const uint8_t* digest, uint8_t* sig) { mix(k, 48, digest, 48, sig, 96); return true; }
bool p256Ecdh(const uint8_t* k, const uint8_t* peer, uint8_t* x) { mix(k, 32, peer, 65, x, 32); return true; }
bool p384Ecdh(const uint8_t* k, const uint8_t* peer, uint8_t* x) { mix(k, 48, peer, 97, x, 48); return true; }
bool x25519PublicKey(const uint8_t* k, uint8_t* p) { mix(k, 32, nullptr, 0, p, 32); return true; }
bool x25519(const uint8_t* k, const uint8_t* peer, uint8_t* x) { mix(k, 32, peer, 32, x, 32); return true; }
bool ed25519PublicKey(const uint8_t* k, uint8_t* p) { mix(k, 32, nullptr, 0, p, 32); return true; }
bool ed25519Sign(const uint8_t* k, const uint8_t* msg, size_t len, uint8_t* sig) {
    mix(k, 32, msg, len, sig, 64);
    return true;
}

bool aesEncryptBlock(const uint8_t* key, size_t keyLen, const uint8_t* in, uint8_t* out) {
    mix(key, keyLen, in, AES_BLOCK_LEN, out, AES_BLOCK_LEN);
    return true;
}
void tdesEncryptBlock(const uint8_t* key, const uint8_t* in, uint8_t* out) {
    mix(key, TDES_KEY_LEN, in, TDES_BLOCK_LEN, out, TDES_BLOCK_LEN);
}

// The blob is n_bits (2), p and q.
bool rsaBuildKey(uint16_t bits, const uint8_t*, size_t, const uint8_t* p, size_t pLen, const uint8_t* q, size_t qLen,
                 uint8_t* blob, size_t cap, size_t* len) {
    if (pLen != bits / 16u || qLen != pLen || cap < 2 + 2 * pLen || p[pLen - 1] % 2 == 0) return false;
    blob[0] = static_cast<uint8_t>(bits >> 8);
    blob[1] = static_cast<uint8_t>(bits);
    std::memcpy(blob + 2, p, pLen);
    std::memcpy(blob + 2 + pLen, q, qLen);
    *len = 2 + 2 * pLen;
    return true;
}
bool rsaCrtMatches(const uint8_t* blob, size_t, const uint8_t* dp, size_t, const uint8_t*, size_t, const uint8_t*,
                   size_t) {
    return dp[0] == blob[2];
}
bool rsaGenerateKey(uint16_t bits, RandomFn random, uint8_t* blob, size_t, size_t* len) {
    Bytes p(bits / 16);
    Bytes q(bits / 16);
    if (!random(p.data(), p.size()) || !random(q.data(), q.size())) return false;
    p.back() |= 1;
    return rsaBuildKey(bits, nullptr, 0, p.data(), p.size(), q.data(), q.size(), blob, RSA_KEY_MAX, len);
}
bool rsaPublicKey(const uint8_t* blob, size_t len, uint8_t* n, size_t, size_t* nLen, uint8_t* e, size_t, size_t* eLen) {
    *nLen = len - 2;
    mix(blob, len, nullptr, 0, n, *nLen);
    n[0] |= 0x80;
    e[0] = e[2] = 1;
    e[1] = 0;
    *eLen = 3;
    return true;
}
bool rsaPrivate(const uint8_t* blob, size_t len, const uint8_t* in, size_t inLen, uint8_t* out) {
    if (inLen != len - 2) return false;
    mix(blob, len, in, inLen, out, inLen);
    return true;
}

}  // namespace cdc::crypto
