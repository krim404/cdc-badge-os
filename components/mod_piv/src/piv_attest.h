/*
 * PIV attestation: certificates that say a key was generated on this badge,
 * signed with the attestation key F9, whose certificate is the object 5FFF01.
 *
 * The badge makes both at first need: a P-256 key in the key store and a
 * self-signed CA certificate. A host may replace them with IMPORT KEY and PUT
 * DATA. Subject and issuer of a certificate made here name the CDC Badge. The
 * extensions use the layout of Yubico's PIV attestation:
 *
 *   1.3.6.1.4.1.41482.3.3  version, 3 bytes
 *   1.3.6.1.4.1.41482.3.7  serial number (GET SERIAL), INTEGER
 *   1.3.6.1.4.1.41482.3.8  PIN policy and touch policy, 2 bytes
 *   1.3.6.1.4.1.41482.3.9  form factor, 1 byte (0: unknown)
 *
 * Works on piv_backend_t only, so it runs in host tests.
 */

#pragma once
#include "piv_defs.h"

namespace cdc::mod_piv {

/**
 * \brief Makes the attestation key and its certificate where they are missing.
 *
 * A certificate that does not belong to a key generated on the badge is
 * replaced. For an imported key only the host can supply it.
 * \return `true` when key and certificate belong together.
 */
bool attestationReady(const piv_backend_t& backend);

/**
 * \brief Writes the attestation certificate of a key slot.
 * \param out DER certificate.
 * \param[in,out] len Capacity of \p out; the length on success.
 * \return PIV_SW_OK, PIV_SW_REF_NOT_FOUND for an empty slot, PIV_SW_DATA_INVALID
 *         for a key that was not generated on the badge, PIV_SW_CONDITIONS
 *         without a usable attestation key and certificate, or
 *         PIV_SW_MEMORY_FAILURE.
 */
uint16_t attestKey(const piv_backend_t& backend, uint8_t keyRef, uint8_t* out, size_t* len);

} // namespace cdc::mod_piv
