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

// Data objects (full BER tags) with a meaning for the card.
constexpr uint32_t PIV_OBJ_DISCOVERY    = 0x7E;
constexpr uint32_t PIV_OBJ_CHUID        = 0x5FC102;
constexpr uint32_t PIV_OBJ_FINGERPRINTS = 0x5FC103;
constexpr uint32_t PIV_OBJ_CCC          = 0x5FC107;
constexpr uint32_t PIV_OBJ_FACIAL       = 0x5FC108;
// Printed information; Yubico tools keep the PIN-protected management key here.
constexpr uint32_t PIV_OBJ_PRINTED      = 0x5FC109;
constexpr uint32_t PIV_OBJ_IRIS         = 0x5FC121;
// Certificate of the attestation key F9.
constexpr uint32_t PIV_OBJ_ATTESTATION  = 0x5FFF01;
// Every tag in this range is an object: the ones of SP 800-73-4, those of
// Yubico tools (5FFF00 and up) and any a host chooses.
constexpr uint32_t PIV_OBJ_FIRST = 0x5F0000;
constexpr uint32_t PIV_OBJ_LAST  = 0x5FFFFF;

// How GET DATA and PUT DATA treat an object tag.
enum PivObjectKind {
    PIV_OBJECT_UNKNOWN,          // not on this card: GET 6A82, PUT 6A80
    PIV_OBJECT_GENERATED,        // built on the card (Discovery), PUT 6A80
    PIV_OBJECT_STORED_OR_BUILT,  // stored once a host writes it, else built (CHUID, CCC)
    PIV_OBJECT_STORED,
    PIV_OBJECT_STORED_PIN_READ,  // stored, GET only after VERIFY (SP 800-73-4: printed
                                 // information, fingerprints, facial and iris images)
};

/**
 * \brief Table index of a key slot: 9A, 9C, 9D, 9E, then the retired slots.
 * \return Index below PIV_KEY_SLOTS, or -1 for any other reference, F9 included.
 */
int pivKeyIndex(uint8_t keyRef);

/** \brief Whether a reference names a key slot: one of the table or F9. */
bool pivIsKeySlot(uint8_t keyRef);

/**
 * \brief Key reference at a table index (inverse of pivKeyIndex()).
 * \param index Below PIV_KEY_SLOTS.
 */
uint8_t pivKeyRef(int index);

/**
 * \brief PIN policy of a key slot when GENERATE names none (NIST SP 800-73-4:
 *        9C before every signature, 9E never, the others once; F9 never).
 */
uint8_t pivDefaultPinPolicy(uint8_t keyRef);

/** \brief Modulus length of an RSA algorithm in bytes, 0 for any other. */
size_t pivRsaLen(uint8_t alg);

/**
 * \brief Length of the private key of the other algorithms: scalar, seed or
 *        X25519 key; 0 for RSA and unknown algorithms.
 */
size_t pivEccKeyLen(uint8_t alg);

/**
 * \brief Key length of a management key algorithm.
 * \return 24 for 3DES and AES-192, 16 for AES-128, 32 for AES-256, 0 when not supported.
 */
size_t pivMgmtKeyLen(uint8_t alg);

/**
 * \brief Block length of a management key algorithm: 8 for 3DES, 16 for AES,
 *        0 when not supported.
 */
size_t pivMgmtBlockLen(uint8_t alg);

/** \brief Classifies a data object tag (see PivObjectKind). */
PivObjectKind pivObjectKind(uint32_t objectTag);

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
