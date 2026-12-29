/**
 * \file
 * \brief Request parsing and response encoding of the hmac-secret extension
 *        (CTAP 2.1 section 12.5) and hmac-secret-mc (CTAP 2.2 section 12.8),
 *        and the authenticator extension outputs of authData.
 *
 * Pure logic without crypto, testable on the host. ctap2.cpp derives the
 * shared secret, verifies saltAuth, decrypts the salts and computes the
 * outputs.
 */

#pragma once

#include <cstddef>
#include <cstdint>

#include "mod_fido2/cbor_helpers.h"
#include "mod_fido2/ctap2.h"

namespace cdc::mod_fido2 {

/// Length of one salt and of one output (HMAC-SHA-256).
inline constexpr size_t kHmacSecretSaltLen = 32;

/// Longest salt plaintext: two salts.
inline constexpr size_t kHmacSecretSaltsMax = 2 * kHmacSecretSaltLen;

/// Longest saltEnc and longest encrypted output: protocol 2 IV and two salts.
inline constexpr size_t kHmacSecretEncMax = PIN_IV_SIZE + kHmacSecretSaltsMax;

/// Longest saltAuth: protocol 2 authenticate() output.
inline constexpr size_t kHmacSecretSaltAuthMax = 32;

/// Longest authData extensions map: map header, "credProtect": level,
/// "hmac-secret": true, "minPinLength": value, "hmac-secret-mc": encrypted outputs.
inline constexpr size_t kExtensionOutputsMax =
    1 + (1 + 11 + 1) + (1 + 11 + 1) + (1 + 12 + 2) + (1 + 14 + 2 + kHmacSecretEncMax);

/// Input map of hmac-secret (getAssertion) and hmac-secret-mc (makeCredential).
/// Each buffer holds one byte more than the longest valid value.
struct HmacSecretInput {
    bool has_key;                                   ///< keyAgreement (0x01) present
    bool key_valid;                                 ///< it has the form cbor_read_cose_key_agreement() requires
    uint8_t key_x[32];
    uint8_t key_y[32];
    bool has_salt_enc;                              ///< saltEnc (0x02) present
    uint8_t salt_enc[kHmacSecretEncMax + 1];
    size_t salt_enc_len;
    bool has_salt_auth;                             ///< saltAuth (0x03) present
    uint8_t salt_auth[kHmacSecretSaltAuthMax + 1];
    size_t salt_auth_len;
    uint64_t protocol;                              ///< pinUvAuthProtocol (0x04), 1 when absent
};

/**
 * \brief Parses an hmac-secret or hmac-secret-mc input map. Unknown keys are
 *        skipped; pinUvAuthProtocol defaults to 1 (CTAP 2.1 12.5).
 * \param r Reader positioned at the map.
 * \param in Output.
 * \return `false` on malformed CBOR, a value of the wrong type or a byte
 *         string longer than its buffer.
 */
bool hmacSecretParse(cbor_reader_t *r, HmacSecretInput *in);

/**
 * \brief Parameter check before any crypto.
 * \param in Parsed input.
 * \return CTAP2_ERR_MISSING_PARAMETER without keyAgreement, saltEnc or saltAuth,
 *         CTAP1_ERR_INVALID_PARAMETER for a pinUvAuthProtocol other than 1 or 2,
 *         otherwise CTAP2_OK.
 */
uint8_t hmacSecretCheck(const HmacSecretInput &in);

/**
 * \brief Length of the salt plaintext a saltEnc decrypts to.
 * \param protocol pinUvAuthProtocol 1 or 2 (protocol 2 carries a 16-byte IV).
 * \param salt_enc_len Length of saltEnc.
 * \return 32 (one salt) or 64 (two salts), 0 for any other length.
 */
size_t hmacSecretSaltsLen(uint64_t protocol, size_t salt_enc_len);

/// Authenticator extension outputs of authData; absent members are left out.
struct ExtensionOutputs {
    uint8_t cred_protect;                   ///< "credProtect" level, 0 to leave it out
    bool hmac_secret_created;               ///< "hmac-secret": true (makeCredential)
    const uint8_t *hmac_secret;             ///< "hmac-secret": encrypted outputs (getAssertion), or nullptr
    size_t hmac_secret_len;
    uint8_t min_pin_length;                 ///< "minPinLength" value (makeCredential), 0 to leave it out
    const uint8_t *hmac_secret_mc;          ///< "hmac-secret-mc": encrypted outputs, or nullptr
    size_t hmac_secret_mc_len;
};

/**
 * \brief Encodes the authData extensions map in CTAP canonical key order
 *        (credProtect, hmac-secret, minPinLength, hmac-secret-mc).
 * \param ext Outputs to encode.
 * \param out Output buffer, kExtensionOutputsMax bytes cover every output.
 * \param out_size Capacity of `out`.
 * \return Encoded length, 0 when there is no output or it does not fit.
 */
size_t encodeExtensionOutputs(const ExtensionOutputs &ext, uint8_t *out, size_t out_size);

}  // namespace cdc::mod_fido2
