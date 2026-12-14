/*
 * PIV data-object builders: SELECT response (APT), CHUID, CCC, Discovery.
 * Pure functions (host-testable); the raw GUID / CCC id come from piv_state.
 */

#pragma once
#include <stdint.h>
#include <stddef.h>

#include "piv_defs.h"

namespace cdc::mod_piv {

// Full PIV AID (RID A0 00 00 03 08 + app 00 00 10 00 + version 01 00).
extern const uint8_t kPivAid[PIV_AID_LEN];

// 5FC1xx data-object tags (full BER tags).
constexpr uint32_t PIV_OBJ_CHUID     = 0x5FC102;
constexpr uint32_t PIV_OBJ_CCC       = 0x5FC107;
constexpr uint32_t PIV_OBJ_CERT_9A   = 0x5FC105;
constexpr uint32_t PIV_OBJ_CERT_9E   = 0x5FC101;
constexpr uint32_t PIV_OBJ_CERT_9C   = 0x5FC10A;
constexpr uint32_t PIV_OBJ_CERT_9D   = 0x5FC10B;
// Certificates of the retired slots: 5FC10D (key 82) to 5FC120 (key 95).
constexpr uint32_t PIV_OBJ_CERT_RETIRED_FIRST = 0x5FC10D;
constexpr uint32_t PIV_OBJ_DISCOVERY = 0x7E;
// Printed information; Yubico tools keep the PIN-protected management key here.
constexpr uint32_t PIV_OBJ_PRINTED   = 0x5FC109;
// Yubico administrative data (PIVMAN flags).
constexpr uint32_t PIV_OBJ_ADMIN     = 0x5FFF00;

// How GET DATA and PUT DATA treat an object tag.
enum PivObjectKind {
    PIV_OBJECT_UNKNOWN,          // not on this card: GET 6A82, PUT 6A80
    PIV_OBJECT_GENERATED,        // built on the card (Discovery), PUT 6A80
    PIV_OBJECT_STORED_OR_BUILT,  // stored once a host writes it, else built (CHUID, CCC)
    PIV_OBJECT_STORED,           // certificates of this card's slots, admin data
    PIV_OBJECT_STORED_PIN_READ,  // stored, GET only after VERIFY (printed information)
};

/**
 * \brief Table index of a key slot: 9A, 9C, 9D, 9E, then the retired slots.
 * \param retiredKeys Retired slots this card provides.
 * \return Index below PIV_STANDARD_KEYS + retiredKeys, or -1 when the card
 *         has no such key slot.
 */
int pivKeyIndex(uint8_t keyRef, uint8_t retiredKeys);

/**
 * \brief Key reference at a table index (inverse of pivKeyIndex()).
 * \param index Below PIV_STANDARD_KEYS + PIV_RETIRED_KEYS_MAX.
 */
uint8_t pivKeyRef(int index);

/**
 * \brief PIN policy of a key slot when GENERATE names none (NIST SP 800-73-4:
 *        9C before every signature, 9E never, the others once).
 */
uint8_t pivDefaultPinPolicy(uint8_t keyRef);

/**
 * \brief Key length of a management key algorithm.
 * \return 24 for 3DES, 16 for AES-128, 32 for AES-256, 0 when not supported.
 */
size_t pivMgmtKeyLen(uint8_t alg);

/**
 * \brief Block length of a management key algorithm: 8 for 3DES, 16 for AES,
 *        0 when not supported.
 */
size_t pivMgmtBlockLen(uint8_t alg);

/**
 * \brief Maps a certificate object tag to its PIV key reference.
 * \param retiredKeys Retired slots this card provides.
 * \return Key ref, or 0 if the tag is not a cert object of this card.
 */
uint8_t certObjectToKeyRef(uint32_t objectTag, uint8_t retiredKeys);

/**
 * \brief Classifies a data object tag (see PivObjectKind).
 * \param retiredKeys Retired slots this card provides.
 */
PivObjectKind pivObjectKind(uint32_t objectTag, uint8_t retiredKeys);

/**
 * \brief Builds the SELECT Application Property Template (tag 0x61).
 * \return APT length, or 0 on overflow.
 */
size_t buildApt(uint8_t* out, size_t outCap);

/**
 * \brief Builds the CHUID object body (content inside tag 0x53).
 * \param guid 16-byte Card UUID (tag 0x34).
 * \return Body length, or 0 on overflow.
 */
size_t buildChuid(const uint8_t guid[16], uint8_t* out, size_t outCap);

/**
 * \brief Builds the CCC object body (content inside tag 0x53).
 * \param cardId 14-byte card identifier embedded in the F0 field.
 * \return Body length, or 0 on overflow.
 */
size_t buildCcc(const uint8_t cardId[14], uint8_t* out, size_t outCap);

/**
 * \brief Builds the Discovery Object (bare tag 0x7E, not wrapped in 0x53).
 * \return Object length including the 0x7E tag, or 0 on overflow.
 */
size_t buildDiscovery(uint8_t* out, size_t outCap);

} // namespace cdc::mod_piv
