/**
 * \file soft_key.h
 * \brief OpenPGP private keys in software, sealed in the key store.
 *
 * Holds the algorithms the TROPIC01 has no slot for and 0.9.4 had no record
 * for: P-384 and X25519 of the SIG, DEC and AUT keys, and every algorithm of
 * the attestation key. RSA and P-256 keys of SIG, DEC and AUT live in R-Memory
 * (GpgStorage.h). Every key role has two banks, like there.
 */

#pragma once

#include "cdc_core/Crypto.h"
#include "cdc_core/KeyStore.h"
#include "cdc_core/Rsa.h"
#include "cdc_core/WipedPsram.h"
#include "cdc_core/X509.h"

#include <cstddef>
#include <cstdint>

namespace cdc::mod_gpg {

/** \brief Algorithm of a software key; the value is stored as the record type. */
enum class SoftAlg : uint8_t { P256 = 1, P384 = 2, X25519 = 3, Rsa = 4 };

/** \brief A key pair. The secret is the scalar, the X25519 key or the blob of Rsa.h. */
struct SoftKey {
    SoftAlg alg;
    uint8_t pub[crypto::P384_POINT_LEN];  ///< Point as the card returns it; unused for RSA.
    size_t pubLen;
    uint8_t secret[crypto::RSA_KEY_MAX];
    size_t secretLen;
};

/** \brief A key on the heap, wiped when released; empty without memory. */
using SoftKeyPtr = core::WipedPsramPtr<SoftKey>;

/** \brief Bytes of the secret of an elliptic curve algorithm, 0 for RSA. */
size_t softSecretLen(SoftAlg alg);

/** \brief Draws a new key. \param rsaBits Modulus size, RSA only. */
[[nodiscard]] bool softKeyGenerate(SoftAlg alg, uint16_t rsaBits, SoftKey* out);

/**
 * \brief Makes a key from an imported secret of softSecretLen() bytes in the
 *        byte order of the algorithm.
 * \return `false` for a value that is no private key.
 */
[[nodiscard]] bool softKeyFromSecret(SoftAlg alg, const uint8_t* secret, SoftKey* out);

/** \brief Stores the key of a role (0 SIG, 1 DEC, 2 AUT, 3 ATT) in a bank. */
[[nodiscard]] core::KeyStore::Result softKeySave(int role, bool bank, const SoftKey& key);

/** \brief Loads the key of a role; empty when there is none that opens. */
[[nodiscard]] SoftKeyPtr softKeyLoad(int role, bool bank);

/** \brief Erases the key of a role in a bank; NOT_FOUND when there is none. */
core::KeyStore::Result softKeyErase(int role, bool bank);

/** \brief Whether the key store holds a key of any role. */
bool softKeyAny();

/** \brief The certificate of the attestation key, at most \p len bytes. \param[in,out] len Capacity; the length. */
[[nodiscard]] core::KeyStore::Result softCertSave(const uint8_t* cert, size_t len);
[[nodiscard]] bool softCertLoad(uint8_t* cert, size_t* len);
core::KeyStore::Result softCertErase();

/** \brief The public key for X.509 and for the card answer; views \p key and \p rsa. */
struct SoftRsaPublic {
    uint8_t n[crypto::RSA_MODULUS_MAX];
    uint8_t e[32];
};
[[nodiscard]] bool softPublicKey(const SoftKey& key, SoftRsaPublic* rsa, x509::PublicKey* out);

/// Longest ECDSA signature of a software key (r, s).
inline constexpr size_t SOFT_SIG_MAX = crypto::P384_SIG_LEN;

/**
 * \brief ECDSA over a hash of any length: its leftmost bits when it is longer
 *        than the curve, its integer value when it is shorter (FIPS 186-4 6.4).
 * \param sig SOFT_SIG_MAX bytes.
 * \return Length of the signature (r, s), 0 on failure.
 */
size_t softEcdsaSign(const SoftKey& key, const uint8_t* hash, size_t len, uint8_t* sig);

/**
 * \brief ECDH or X25519 with a P-384 or X25519 key.
 * \param peer Public key in the form of SoftKey::pub.
 * \param shared 48 bytes.
 * \return Length of the shared secret, 0 on failure or for a peer that is no
 *         public key of the curve.
 */
size_t softEcdh(const SoftKey& key, const uint8_t* peer, size_t peerLen, uint8_t* shared);

}  // namespace cdc::mod_gpg
