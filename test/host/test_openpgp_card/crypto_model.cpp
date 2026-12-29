/**
 * \file
 * \brief Models of the key operations of cdc_core/Crypto.h and Rsa.h: every
 *        result is a hash of the inputs, so a test can compute the expected
 *        one with the same call. A public key belongs to one private key, a
 *        shared secret only to its key and peer. Known answers of the real
 *        functions: tools/tests/test_crypto_vectors.py.
 */
#include "cdc_core/Rsa.h"

#include "../fakes/CryptoFake.h"

#include <initializer_list>

namespace cdc::crypto {
namespace {

struct Part {
    const void* data;
    size_t len;
};

/** Fills \p out with hashes of a label, a counter and the parts. */
void expand(const char* label, std::initializer_list<Part> parts, uint8_t* out, size_t len) {
    uint8_t block[SHA256_LEN];
    for (uint8_t counter = 0; len > 0; ++counter) {
        Hasher h(Hash::Sha256);
        h.update(label, std::strlen(label));
        h.update(&counter, 1);
        for (const Part& p : parts) h.update(p.data, p.len);
        (void)h.finish(block);
        const size_t n = len < sizeof(block) ? len : sizeof(block);
        std::memcpy(out, block, n);
        out += n;
        len -= n;
    }
}

bool zero(const uint8_t* p, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        if (p[i] != 0) return false;
    }
    return true;
}

bool pointOf(const char* label, const uint8_t* key, size_t len, uint8_t* out, size_t outLen) {
    if (zero(key, len)) return false;
    expand(label, {{key, len}}, out, outLen);
    if (outLen != 32) out[0] = 0x04;
    return true;
}

}  // namespace

bool aesCbcEncrypt(const uint8_t*, size_t, const uint8_t[AES_BLOCK_LEN], const uint8_t*, size_t, uint8_t*) { return false; }
bool aesCbcDecrypt(const uint8_t*, size_t, const uint8_t[AES_BLOCK_LEN], const uint8_t*, size_t, uint8_t*) { return false; }

bool aesGcm256Seal(const uint8_t key[32], const uint8_t* iv, size_t ivLen, const uint8_t* aad, size_t aadLen,
                   const uint8_t* pt, size_t ptLen, uint8_t* ct, uint8_t tag[GCM_TAG_LEN]) {
    for (size_t i = 0; i < ptLen; ++i) ct[i] = pt[i] ^ key[i % 32] ^ iv[i % ivLen];
    expand("tag", {{key, 32}, {iv, ivLen}, {aad, aadLen}, {ct, ptLen}}, tag, GCM_TAG_LEN);
    return true;
}
bool aesGcm256Open(const uint8_t key[32], const uint8_t* iv, size_t ivLen, const uint8_t* aad, size_t aadLen,
                   const uint8_t* ct, size_t ctLen, const uint8_t tag[GCM_TAG_LEN], uint8_t* pt) {
    uint8_t expected[GCM_TAG_LEN];
    expand("tag", {{key, 32}, {iv, ivLen}, {aad, aadLen}, {ct, ctLen}}, expected, GCM_TAG_LEN);
    if (std::memcmp(expected, tag, GCM_TAG_LEN) != 0) return false;
    for (size_t i = 0; i < ctLen; ++i) pt[i] = ct[i] ^ key[i % 32] ^ iv[i % ivLen];
    return true;
}

bool p256PublicKey(const uint8_t s[P256_SCALAR_LEN], uint8_t p[P256_POINT_LEN]) { return pointOf("p256", s, 32, p, 65); }
bool p256Generate(RandomFn random, uint8_t s[P256_SCALAR_LEN], uint8_t p[P256_POINT_LEN]) {
    return random(s, P256_SCALAR_LEN) && p256PublicKey(s, p);
}
bool p256Sign(const uint8_t s[P256_SCALAR_LEN], const uint8_t digest[SHA256_LEN], uint8_t sig[P256_SIG_LEN]) {
    uint8_t point[P256_POINT_LEN];
    if (!p256PublicKey(s, point)) return false;
    expand("ecdsa", {{point, sizeof(point)}, {digest, SHA256_LEN}}, sig, P256_SIG_LEN);
    return true;
}
bool p256Verify(const uint8_t point[P256_POINT_LEN], const uint8_t* digest, size_t len, const uint8_t sig[P256_SIG_LEN]) {
    uint8_t expected[P256_SIG_LEN];
    expand("ecdsa", {{point, P256_POINT_LEN}, {digest, len}}, expected, sizeof(expected));
    return std::memcmp(sig, expected, sizeof(expected)) == 0;
}
bool p256Ecdh(const uint8_t s[P256_SCALAR_LEN], const uint8_t peer[P256_POINT_LEN], uint8_t shared[32]) {
    expand("ecdh", {{s, P256_SCALAR_LEN}, {peer, P256_POINT_LEN}}, shared, 32);
    return true;
}
bool p384PublicKey(const uint8_t s[P384_SCALAR_LEN], uint8_t p[P384_POINT_LEN]) { return pointOf("p384", s, 48, p, 97); }
bool p384Generate(RandomFn random, uint8_t s[P384_SCALAR_LEN], uint8_t p[P384_POINT_LEN]) {
    return random(s, P384_SCALAR_LEN) && p384PublicKey(s, p);
}
bool p384Sign(const uint8_t s[P384_SCALAR_LEN], const uint8_t digest[P384_SCALAR_LEN], uint8_t sig[P384_SIG_LEN]) {
    uint8_t point[P384_POINT_LEN];
    if (!p384PublicKey(s, point)) return false;
    expand("ecdsa", {{point, sizeof(point)}, {digest, P384_SCALAR_LEN}}, sig, P384_SIG_LEN);
    return true;
}
bool p384Ecdh(const uint8_t s[P384_SCALAR_LEN], const uint8_t peer[P384_POINT_LEN], uint8_t shared[P384_SCALAR_LEN]) {
    expand("ecdh", {{s, P384_SCALAR_LEN}, {peer, P384_POINT_LEN}}, shared, P384_SCALAR_LEN);
    return true;
}
bool x25519PublicKey(const uint8_t k[X25519_LEN], uint8_t pub[X25519_LEN]) { return pointOf("x25519", k, 32, pub, 32); }
bool x25519(const uint8_t k[X25519_LEN], const uint8_t peer[X25519_LEN], uint8_t shared[X25519_LEN]) {
    if (zero(peer, X25519_LEN)) return false;
    expand("ecdh", {{k, X25519_LEN}, {peer, X25519_LEN}}, shared, X25519_LEN);
    return true;
}
bool ed25519PublicKey(const uint8_t s[ED25519_SEED_LEN], uint8_t pub[ED25519_PUB_LEN]) { return pointOf("ed25519", s, 32, pub, 32); }
bool ed25519Sign(const uint8_t s[ED25519_SEED_LEN], const uint8_t* msg, size_t len, uint8_t sig[ED25519_SIG_LEN]) {
    expand("eddsa", {{s, ED25519_SEED_LEN}, {msg, len}}, sig, ED25519_SIG_LEN);
    return true;
}

// The blob of the model is the modulus size and a hash of the primes.
static constexpr size_t MODEL_BLOB = 2 + SHA256_LEN;
static size_t modulusLen(const uint8_t* blob) { return ((blob[0] << 8) | blob[1]) / 8; }

bool rsaBuildKey(uint16_t bits, const uint8_t* e, size_t eLen, const uint8_t* p, size_t pLen, const uint8_t* q,
                 size_t qLen, uint8_t* blob, size_t cap, size_t* len) {
    if (pLen + qLen != bits / 8u || cap < MODEL_BLOB) return false;
    blob[0] = static_cast<uint8_t>(bits >> 8);
    blob[1] = static_cast<uint8_t>(bits);
    expand("rsa", {{e, eLen}, {p, pLen}, {q, qLen}}, blob + 2, SHA256_LEN);
    *len = MODEL_BLOB;
    return true;
}
bool rsaGenerateKey(uint16_t bits, RandomFn random, uint8_t* blob, size_t cap, size_t* len) {
    uint8_t prime[RSA_MODULUS_MAX / 2];
    return random(prime, bits / 16) &&
           rsaBuildKey(bits, nullptr, 0, prime, bits / 16, prime, bits / 16, blob, cap, len);
}
bool rsaPublicKey(const uint8_t* blob, size_t len, uint8_t* n, size_t nCap, size_t* nLen, uint8_t* e, size_t eCap,
                  size_t* eLen) {
    if (len != MODEL_BLOB || modulusLen(blob) > nCap || eCap < 3) return false;
    *nLen = modulusLen(blob);
    expand("modulus", {{blob, len}}, n, *nLen);
    n[0] |= 0x80;
    std::memcpy(e, "\x01\x00\x01", 3);
    *eLen = 3;
    return true;
}
bool rsaSign(const uint8_t* blob, size_t len, const uint8_t* info, size_t infoLen, uint8_t* sig, size_t cap, size_t* sigLen) {
    if (len != MODEL_BLOB || modulusLen(blob) > cap) return false;
    *sigLen = modulusLen(blob);
    expand("rsasig", {{blob, len}, {info, infoLen}}, sig, *sigLen);
    return true;
}
bool rsaDecrypt(const uint8_t* blob, size_t len, const uint8_t* ct, size_t ctLen, uint8_t* pt, size_t cap, size_t* ptLen) {
    if (len != MODEL_BLOB || ctLen != modulusLen(blob) || cap < SHA256_LEN) return false;
    expand("rsadec", {{blob, len}, {ct, ctLen}}, pt, SHA256_LEN);
    *ptLen = SHA256_LEN;
    return true;
}

}  // namespace cdc::crypto
