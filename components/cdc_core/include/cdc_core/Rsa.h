/**
 * \file Rsa.h
 * \brief RSA private keys in software, 1024 to 4096 bits.
 *
 * The TROPIC01 secure element handles only ECC, so RSA keys are software
 * keys. A private key is a serialized blob, all length fields big-endian:
 *
 *   [n_bits:u16][e_len:u16][e...][p_len:u16][p...][q_len:u16][q...]
 *
 * Only the two primes and the public exponent are kept; the crypto library
 * computes the other values on load. OpenPGP and PIV store this blob sealed.
 *
 * Every private operation blinds base and exponents and checks its result
 * with the public key, so a computing fault yields an error, never a wrong
 * signature.
 */

#pragma once

#include "cdc_core/Crypto.h"

#include <cstddef>
#include <cstdint>

namespace cdc::crypto {

/// Longest modulus in bytes (RSA-4096).
inline constexpr size_t RSA_MODULUS_MAX = 512;
/// Room for the blob of any key with a public exponent of up to 32 bytes.
inline constexpr size_t RSA_KEY_MAX = 8 + 32 + RSA_MODULUS_MAX;

/**
 * \brief Serialises raw RSA components into a private-key blob.
 * \param n_bits Modulus length in bits (1024 / 2048 / 3072 / 4096).
 * \param e Public exponent bytes (big-endian).
 * \param e_len Public exponent length.
 * \param p First prime (big-endian).
 * \param p_len First prime length.
 * \param q Second prime (big-endian).
 * \param q_len Second prime length.
 * \param blob_out Output buffer.
 * \param blob_cap Output capacity.
 * \param blob_len_out Receives the serialized length.
 * \return `true` when the components form a valid RSA private key of
 *         `n_bits` with prime factors.
 */
[[nodiscard]] bool rsaBuildKey(uint16_t n_bits, const uint8_t* e, size_t e_len,
                               const uint8_t* p, size_t p_len, const uint8_t* q, size_t q_len,
                               uint8_t* blob_out, size_t blob_cap, size_t* blob_len_out);

/**
 * \brief Compares the CRT values that come with an imported key with those of
 *        its blob: d mod (p-1), d mod (q-1) and q^-1 mod p, big-endian.
 *
 * They follow from the primes and the public exponent, so a difference means
 * that the key was made for another exponent or that the import is damaged.
 */
[[nodiscard]] bool rsaCrtMatches(const uint8_t* blob, size_t blob_len, const uint8_t* dp, size_t dp_len,
                               const uint8_t* dq, size_t dq_len, const uint8_t* qinv, size_t qinv_len);

/**
 * \brief Generates a fresh RSA key pair and serialises its private blob.
 *        The public exponent is fixed to 65537. This is computationally heavy
 *        on the ESP32-S3 (seconds to minutes for 4096); the APDU path runs it
 *        on the idle-priority CCID worker task.
 * \param n_bits Modulus length in bits (1024 / 2048 / 3072 / 4096).
 * \param random Seeds the key generation: the secure-element TRNG.
 * \param blob_out Output buffer.
 * \param blob_cap Output capacity.
 * \param blob_len_out Receives the serialized length.
 * \return `true` on success.
 */
[[nodiscard]] bool rsaGenerateKey(uint16_t n_bits, RandomFn random, uint8_t* blob_out, size_t blob_cap,
                                  size_t* blob_len_out);

/**
 * \brief Extracts the public modulus and exponent from a private-key blob.
 * \param blob Serialized private-key blob.
 * \param blob_len Blob length.
 * \param n_out Receives the modulus (big-endian, n_bits/8 bytes).
 * \param n_cap Capacity of `n_out`.
 * \param n_len_out Receives the modulus length.
 * \param e_out Receives the public exponent (big-endian).
 * \param e_cap Capacity of `e_out`.
 * \param e_len_out Receives the exponent length.
 * \return `true` on success.
 */
[[nodiscard]] bool rsaPublicKey(const uint8_t* blob, size_t blob_len,
                               uint8_t* n_out, size_t n_cap, size_t* n_len_out,
                               uint8_t* e_out, size_t e_cap, size_t* e_len_out);

/**
 * \brief Raw RSA private operation: \p out = \p in ^ d mod n. The caller pads
 *        and unpads.
 * \param in Value below the modulus, big-endian, \p len bytes.
 * \param len Exactly the modulus length.
 * \param out \p len bytes; wiped on failure.
 */
[[nodiscard]] bool rsaPrivate(const uint8_t* blob, size_t blob_len, const uint8_t* in, size_t len, uint8_t* out);

/**
 * \brief RSASSA-PKCS1-v1.5 signature over a host-supplied DigestInfo.
 *
 * GnuPG sends the full DER DigestInfo as the PSO:CDS / INTERNAL AUTHENTICATE
 * payload; the card applies the EMSA-PKCS1-v1.5 padding and the raw RSA
 * private operation.
 * \param blob Serialized private-key blob.
 * \param blob_len Blob length.
 * \param digestinfo DigestInfo bytes to sign.
 * \param di_len DigestInfo length.
 * \param sig_out Output signature buffer (>= n_bits/8 bytes).
 * \param sig_cap Capacity of `sig_out`.
 * \param sig_len_out Receives the signature length (= n_bits/8).
 * \return `true` on success.
 */
[[nodiscard]] bool rsaSign(const uint8_t* blob, size_t blob_len,
                               const uint8_t* digestinfo, size_t di_len,
                               uint8_t* sig_out, size_t sig_cap, size_t* sig_len_out);

/**
 * \brief RSASSA-PKCS1-v1.5 verification over a DigestInfo with a public key.
 * \param n Modulus (big-endian, no leading zero byte) of 2048, 3072 or 4096 bits.
 * \param n_len Modulus length in bytes.
 * \param e Public exponent (big-endian).
 * \param e_len Public exponent length.
 * \param digestinfo DigestInfo bytes that were signed.
 * \param di_len DigestInfo length.
 * \param sig Signature, exactly `n_len` bytes.
 * \return `true` if the signature is valid.
 */
[[nodiscard]] bool rsaVerify(const uint8_t* n, size_t n_len, const uint8_t* e, size_t e_len,
                               const uint8_t* digestinfo, size_t di_len, const uint8_t* sig);

/**
 * \brief RSAES-PKCS1-v1.5 decryption of a cryptogram.
 * \param blob Serialized private-key blob.
 * \param blob_len Blob length.
 * \param ct Ciphertext (exactly n_bits/8 bytes).
 * \param ct_len Ciphertext length.
 * \param pt_out Output plaintext buffer.
 * \param pt_cap Capacity of `pt_out`.
 * \param pt_len_out Receives the recovered plaintext length.
 * \return `true` on success.
 */
[[nodiscard]] bool rsaDecrypt(const uint8_t* blob, size_t blob_len,
                               const uint8_t* ct, size_t ct_len,
                               uint8_t* pt_out, size_t pt_cap, size_t* pt_len_out);

/**
 * \brief End-to-end self-test (agent debug build only): generate a key,
 *        serialise/reload its blob, then sign+verify and encrypt+decrypt a
 *        known sample. Exercises the full
 *        software RSA path on the running firmware (no SE / NVS).
 * \param n_bits Modulus length to test (2048 / 3072 / 4096).
 * \return `true` if every step round-trips correctly.
 */
bool rsaSelftest(uint16_t n_bits);

}  // namespace cdc::crypto
