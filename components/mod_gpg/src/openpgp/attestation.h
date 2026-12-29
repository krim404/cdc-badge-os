/**
 * \file attestation.h
 * \brief Certificates of the OpenPGP attestation key: its own CA certificate
 *        and the statements that a key was generated on this badge.
 *
 * Subject and issuer name the CDC Badge. A statement carries the extensions of
 * Yubico's OpenPGP attestation, 1.3.6.1.4.1.41482.5.x, each value DER encoded:
 *
 *   .1 cardholder name (UTF8String)       .6 signature counter (INTEGER, SIG only)
 *   .2 key source (INTEGER, 1 generated)  .7 serial number (INTEGER)
 *   .3 version (OCTET STRING, 3 bytes)    .8 user interaction flag (OCTET STRING, 1 byte)
 *   .4 fingerprint (OCTET STRING)         .9 form factor (OCTET STRING, 0 unspecified)
 *   .5 generation time (OCTET STRING)
 */

#pragma once

#include "soft_key.h"

#include "cdc_core/X509.h"
#include "mod_gpg/openpgp/constants.h"

namespace cdc::mod_gpg {

/// Largest certificate the card stores.
inline constexpr size_t ATTESTATION_CERT_MAX = 2048;

/** \brief What a statement says about a key. */
struct AttestedKey {
    const char* role;  ///< "SIG", "DEC" or "AUT".
    x509::PublicKey key;
    const char* cardholder;
    const uint8_t* fingerprint;  ///< OPENPGP_FINGERPRINT_SIZE bytes.
    const uint8_t* generated;    ///< 4 bytes, big-endian Unix time.
    const uint32_t* signatures;  ///< Signature counter, nullptr for DEC and AUT.
    const uint8_t* serial;       ///< 4 bytes, big-endian.
    uint8_t uif;
};

/** \brief Whether \p cert is a certificate of \p authority; \p subject then views its subject. */
[[nodiscard]] bool attestationCertMatches(const uint8_t* cert, size_t len, const SoftKey& authority,
                                          x509::Span* subject);

/**
 * \brief Writes the self-signed CA certificate of \p authority.
 * \param[in,out] len Capacity of \p out; the length on success.
 */
[[nodiscard]] bool attestationIssueAuthority(const SoftKey& authority, uint8_t* out, size_t* len);

/** \brief Writes a statement about \p key, signed by \p authority with the name \p issuer. */
[[nodiscard]] bool attestationIssue(const SoftKey& authority, x509::Span issuer, const AttestedKey& key, uint8_t* out,
                                    size_t* len);

}  // namespace cdc::mod_gpg
