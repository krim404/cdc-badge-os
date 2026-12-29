// cdc_core/Crypto.h for the test: the real SHA-256, HMAC and HKDF of
// CryptoFake.h, and stand-ins for P-256 and AES that keep only their algebra.
// The public X is the private key, ECDH hashes both keys in a fixed order, and
// AES-CBC is an XOR stream of key and IV.

#include "../fakes/CryptoFake.h"

#include <algorithm>
#include <array>

namespace cdc::crypto {

bool p256PublicKey(const uint8_t scalar[P256_SCALAR_LEN], uint8_t point[P256_POINT_LEN]) {
    point[0] = 0x04;
    memcpy(point + 1, scalar, 32);
    return sha256(scalar, 32, point + 33);
}

bool p256Generate(RandomFn random, uint8_t scalar[P256_SCALAR_LEN], uint8_t point[P256_POINT_LEN]) {
    return random(scalar, P256_SCALAR_LEN) && p256PublicKey(scalar, point);
}

bool p256Ecdh(const uint8_t scalar[P256_SCALAR_LEN], const uint8_t peer[P256_POINT_LEN], uint8_t sharedX[32]) {
    std::array<uint8_t, 32> a, b;
    memcpy(a.data(), scalar, 32);
    memcpy(b.data(), peer + 1, 32);
    if (b < a) std::swap(a, b);
    uint8_t both[64];
    memcpy(both, a.data(), 32);
    memcpy(both + 32, b.data(), 32);
    return sha256(both, sizeof(both), sharedX);
}

bool p256Sign(const uint8_t scalar[P256_SCALAR_LEN], const uint8_t digest[SHA256_LEN], uint8_t sig[P256_SIG_LEN]) {
    return hmac(Hash::Sha256, scalar, 32, digest, 32, sig) && hmac(Hash::Sha256, scalar, 32, sig, 32, sig + 32);
}

static bool xorStream(const uint8_t* key, size_t keyLen, const uint8_t* iv, const uint8_t* in, size_t len, uint8_t* out) {
    for (size_t i = 0; i < len; ++i) out[i] = in[i] ^ key[i % keyLen] ^ iv[i % AES_BLOCK_LEN];
    return true;
}
bool aesCbcEncrypt(const uint8_t* key, size_t keyLen, const uint8_t iv[AES_BLOCK_LEN], const uint8_t* in, size_t len, uint8_t* out) {
    return xorStream(key, keyLen, iv, in, len, out);
}
bool aesCbcDecrypt(const uint8_t* key, size_t keyLen, const uint8_t iv[AES_BLOCK_LEN], const uint8_t* in, size_t len, uint8_t* out) {
    return xorStream(key, keyLen, iv, in, len, out);
}

}  // namespace cdc::crypto
