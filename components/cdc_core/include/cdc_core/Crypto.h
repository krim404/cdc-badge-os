/**
 * \file Crypto.h
 * \brief The cryptographic primitives of the firmware, on the PSA Crypto API.
 *
 * The only place that talks to the crypto library, except the RSA key
 * arithmetic of the OpenPGP card (mod_gpg/openpgp/rsa.cpp). Every function is
 * safe to call from any task; keys are imported for one call and destroyed.
 * All functions that return `bool` return `false` on any library error and
 * leave no partial secret in their outputs.
 */

#pragma once

#include <psa/crypto.h>

#include <cstddef>
#include <cstdint>

namespace cdc::crypto {

enum class Hash : uint8_t { Sha1, Sha256, Sha512 };

inline constexpr size_t SHA1_LEN = 20;
inline constexpr size_t SHA256_LEN = 32;
inline constexpr size_t SHA512_LEN = 64;
inline constexpr size_t AES_BLOCK_LEN = 16;
inline constexpr size_t GCM_TAG_LEN = 16;
inline constexpr size_t TDES_BLOCK_LEN = 8;
inline constexpr size_t TDES_KEY_LEN = 24;
inline constexpr size_t P256_SCALAR_LEN = 32;
inline constexpr size_t P256_POINT_LEN = 65;  ///< Uncompressed: 0x04, X, Y.
inline constexpr size_t P256_SIG_LEN = 64;    ///< r, s, big endian.

/** \brief Digest length of \p hash in bytes. */
constexpr size_t hashLen(Hash hash) {
    return hash == Hash::Sha1 ? SHA1_LEN : hash == Hash::Sha256 ? SHA256_LEN : SHA512_LEN;
}

/** \brief Fills \p len bytes, `false` when the source fails. */
using RandomFn = bool (*)(uint8_t* out, size_t len);

/** \brief Overwrites secrets; not removed by the optimizer. */
void wipe(void* data, size_t len);
/** \brief Compares without a timing dependency on the contents. */
bool equalConstTime(const void* a, const void* b, size_t len);

/** \brief Hash over data that arrives in parts. An error sticks until finish(). */
class Hasher {
public:
    explicit Hasher(Hash hash);
    ~Hasher();
    Hasher(const Hasher&) = delete;
    Hasher& operator=(const Hasher&) = delete;

    void update(const void* data, size_t len);
    /** \brief Writes hashLen() bytes; `false` if any step failed. Ends the hash. */
    [[nodiscard]] bool finish(uint8_t* out);

private:
    psa_hash_operation_t op_ = PSA_HASH_OPERATION_INIT;
    size_t len_;
    bool ok_;
};

[[nodiscard]] bool hash(Hash hash, const void* data, size_t len, uint8_t* out);
[[nodiscard]] inline bool sha256(const void* data, size_t len, uint8_t out[SHA256_LEN]) {
    return hash(Hash::Sha256, data, len, out);
}

/** \brief HMAC; \p keyLen may be 0. Writes hashLen() bytes. */
[[nodiscard]] bool hmac(Hash hash, const uint8_t* key, size_t keyLen, const uint8_t* data, size_t len, uint8_t* out);

/** \brief HKDF-SHA-256 (RFC 5869); without salt, a salt of 32 zero bytes. */
[[nodiscard]] bool hkdfSha256(const uint8_t* salt, size_t saltLen, const uint8_t* ikm, size_t ikmLen,
                const uint8_t* info, size_t infoLen, uint8_t* out, size_t outLen);

/** \brief PBKDF2-HMAC-SHA-256 (RFC 8018). */
[[nodiscard]] bool pbkdf2Sha256(const char* passphrase, const uint8_t* salt, size_t saltLen, uint32_t iterations,
                  uint8_t* out, size_t outLen);

/**
 * \brief AES-CBC without padding.
 * \param keyLen 16, 24 or 32.
 * \param len Multiple of AES_BLOCK_LEN. \p in and \p out may be the same buffer.
 */
[[nodiscard]] bool aesCbcEncrypt(const uint8_t* key, size_t keyLen, const uint8_t iv[AES_BLOCK_LEN],
                   const uint8_t* in, size_t len, uint8_t* out);
[[nodiscard]] bool aesCbcDecrypt(const uint8_t* key, size_t keyLen, const uint8_t iv[AES_BLOCK_LEN],
                   const uint8_t* in, size_t len, uint8_t* out);
/** \brief Encrypts one AES block. */
[[nodiscard]] bool aesEncryptBlock(const uint8_t* key, size_t keyLen, const uint8_t in[AES_BLOCK_LEN],
                     uint8_t out[AES_BLOCK_LEN]);
/** \brief Encrypts one block with three-key triple DES (EDE). */
void tdesEncryptBlock(const uint8_t key[TDES_KEY_LEN], const uint8_t in[TDES_BLOCK_LEN],
                      uint8_t out[TDES_BLOCK_LEN]);

/** \brief AES-256-GCM: encrypts \p ptLen bytes to \p ct and writes the tag. */
[[nodiscard]] bool aesGcm256Seal(const uint8_t key[32], const uint8_t* iv, size_t ivLen,
                   const uint8_t* aad, size_t aadLen, const uint8_t* pt, size_t ptLen,
                   uint8_t* ct, uint8_t tag[GCM_TAG_LEN]);
/** \brief AES-256-GCM: checks the tag and decrypts; \p pt is wiped on a mismatch. */
[[nodiscard]] bool aesGcm256Open(const uint8_t key[32], const uint8_t* iv, size_t ivLen,
                   const uint8_t* aad, size_t aadLen, const uint8_t* ct, size_t ctLen,
                   const uint8_t tag[GCM_TAG_LEN], uint8_t* pt);

/** \brief Whether \p scalar is a P-256 private key, in [1, n-1]. */
[[nodiscard]] bool p256ValidScalar(const uint8_t scalar[P256_SCALAR_LEN]);
/** \brief Whether \p point is a point of the curve in uncompressed form. */
[[nodiscard]] bool p256ValidPoint(const uint8_t point[P256_POINT_LEN]);
[[nodiscard]] bool p256PublicKey(const uint8_t scalar[P256_SCALAR_LEN], uint8_t point[P256_POINT_LEN]);
/** \brief Draws a private key from \p random and derives its public key. */
[[nodiscard]] bool p256Generate(RandomFn random, uint8_t scalar[P256_SCALAR_LEN], uint8_t point[P256_POINT_LEN]);
/** \brief ECDSA over a 32-byte digest, with a deterministic nonce (RFC 6979). */
[[nodiscard]] bool p256Sign(const uint8_t scalar[P256_SCALAR_LEN], const uint8_t digest[SHA256_LEN],
              uint8_t sig[P256_SIG_LEN]);
[[nodiscard]] bool p256Verify(const uint8_t point[P256_POINT_LEN], const uint8_t* digest, size_t digestLen,
                const uint8_t sig[P256_SIG_LEN]);
/** \brief X coordinate of the shared point; refuses a peer off the curve. */
[[nodiscard]] bool p256Ecdh(const uint8_t scalar[P256_SCALAR_LEN], const uint8_t peer[P256_POINT_LEN],
              uint8_t sharedX[32]);

}  // namespace cdc::crypto
