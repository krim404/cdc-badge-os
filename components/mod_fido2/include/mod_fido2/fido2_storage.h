// FIDO2 Storage Layer (TROPIC01 + NVS)
// Handles credential storage in ECC slots and R-Memory

#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "mod_fido2/fido2.h"

#ifdef __cplusplus
extern "C" {
#endif

// ============================================================================
// Storage Layout
// ============================================================================
// ECC Slots:         Private keys (P-256 or Ed25519 for WebAuthn/SSH)
// R-Memory slots:    Credential metadata (rp_id, user_id, sign_count, curve, etc.)
//                    and per-credential secrets (largeBlobKey, hmac-secret CredRandom)
//                    as header records (ISecureElement::rmemWriteWithHeader)
// NVS "fido2":       largeBlobs array, alwaysUv, enterprise attestation switch, minPinLength RP IDs
//
// Every function is safe to call from any task.

/**
 * Set the slot range of the module. Until it is set the storage holds no slot.
 *
 * @param module_id Module id of the R-Memory record headers
 */
void fido2_storage_set_slot_range(uint8_t ecc_start, uint8_t ecc_end,
                                  uint16_t rmem_start, uint16_t rmem_end, uint8_t module_id);
uint8_t fido2_storage_ecc_start(void);
uint8_t fido2_storage_ecc_end(void);
uint16_t fido2_storage_rmem_start(void);
uint16_t fido2_storage_rmem_end(void);

// ============================================================================
// Initialization
// ============================================================================

/**
 * Initialize storage layer.
 * Loads credential metadata from the R-Memory records into the cache. Only a
 * slot the chip reports empty counts as free; a slot with a corrupt record is
 * reported and blocked, it is never allocated until a delete empties it.
 *
 * @return false without a secure element or a valid slot range, or when a
 *         record slot could not be read (that slot stays blocked)
 */
bool fido2_storage_init(void);

// ============================================================================
// Credential Operations
// ============================================================================

/**
 * Create a new credential in a free slot. An existing credential is never
 * replaced here. The slot is used only after the chip confirmed its record
 * slot empty; a key left there without a record is deleted.
 *
 * @param rp_id Relying Party ID string
 * @param rp_id_hash SHA-256 hash of RP ID (32 bytes)
 * @param user_id User handle (opaque bytes)
 * @param user_id_len Length of user handle
 * @param user_name user.name, cut to 64 bytes (NULL or empty for none)
 * @param display_name user.displayName, cut to 64 bytes (NULL or empty for none)
 * @param resident_key Store as discoverable credential
 * @param cred_protect Credential protection level (0-3)
 * @param curve CDC_CURVE_P256 or CDC_CURVE_ED25519
 * @param out_slot Output: allocated slot index
 * @param out_cred_id Output: credential ID (64 bytes)
 * @param out_pubkey Output: public key (64 bytes for P-256 X||Y, 32 bytes for Ed25519)
 * @return true on success
 */
bool fido2_storage_create_credential(
    const char *rp_id,
    const uint8_t *rp_id_hash,
    const uint8_t *user_id,
    uint8_t user_id_len,
    const char *user_name,
    const char *display_name,
    bool resident_key,
    uint8_t cred_protect,
    uint8_t curve,
    uint8_t *out_slot,
    uint8_t *out_cred_id,
    uint8_t *out_pubkey
);

/**
 * Get curve type for a credential.
 *
 * @param slot Logical slot index
 * @return CDC_CURVE_P256 or CDC_CURVE_ED25519, or 0xFF on error
 */
uint8_t fido2_storage_get_curve(uint8_t slot);

/**
 * Get credential info by slot.
 *
 * @param slot Logical slot index
 * @param info Output structure
 * @return true if credential exists
 */
bool fido2_storage_get_credential(uint8_t slot, fido2_credential_info_t *info);

/**
 * Delete credential by slot.
 *
 * @param slot Logical slot index
 * @return true when key and record are gone
 */
bool fido2_storage_delete_credential(uint8_t slot);

/**
 * Delete the key and record of every slot of the range, also slots the cache
 * does not know.
 *
 * @return true when every slot is empty afterwards
 */
bool fido2_storage_delete_all(void);

/**
 * Replace the names of a credential (CTAP 2.1 updateUserInformation).
 *
 * @param slot Logical slot index
 * @param user_name New user.name, empty to remove it; at most FIDO2_USER_NAME_MAX_LEN - 1 bytes
 * @param display_name New user.displayName, same rules
 * @return true when the record is written
 */
bool fido2_storage_set_user_names(uint8_t slot, const char *user_name, const char *display_name);

/**
 * Read the largeBlobKey of a credential, generated when the credential is created.
 *
 * @param slot Logical slot index
 * @param out Output, FIDO2_LARGE_BLOB_KEY_LEN bytes
 * @return true on success
 */
bool fido2_storage_get_large_blob_key(uint8_t slot, uint8_t *out);

/**
 * Read one hmac-secret CredRandom of a credential (CTAP 2.1 12.5). Both values
 * are random 32-byte secrets generated when the credential is created.
 *
 * @param slot Logical slot index
 * @param uv true for CredRandomWithUV, false for CredRandomWithoutUV
 * @param out Output, FIDO2_CRED_RANDOM_LEN bytes; the caller zeroizes it after use
 * @return true on success
 */
bool fido2_storage_get_cred_random(uint8_t slot, bool uv, uint8_t *out);

/**
 * Increment and persist the sign count of a credential.
 *
 * @param slot Logical slot index
 * @return New sign count, or 0 when it could not be persisted
 */
uint32_t fido2_storage_increment_sign_count(uint8_t slot);

// ============================================================================
// Lookup Operations (use cache - no TROPIC01 access)
// ============================================================================

/**
 * Counter that changes whenever a credential is created, loaded or deleted.
 */
uint32_t fido2_storage_generation(void);

/**
 * Get total credential count.
 */
uint8_t fido2_storage_count(void);

/**
 * Check if slot has a credential.
 */
bool fido2_storage_slot_used(uint8_t slot);

/**
 * Pick a random free slot: no credential and not blocked.
 *
 * @return Slot index, or -1 if full
 */
int8_t fido2_storage_find_free_slot(void);

/**
 * Count the slots a new credential can take.
 */
uint8_t fido2_storage_free_count(void);

/**
 * Find credentials matching RP ID hash.
 *
 * @param rp_id_hash SHA-256 of RP ID
 * @param out_slots Array to store matching slot indices
 * @param max_slots Array size
 * @return Number of matches
 */
uint8_t fido2_storage_find_by_rp(const uint8_t *rp_id_hash,
                                  uint8_t *out_slots, uint8_t max_slots);

/**
 * Find resident (discoverable) credentials matching RP ID hash.
 *
 * @param rp_id_hash SHA-256 of RP ID
 * @param out_slots Array to store matching slot indices
 * @param max_slots Array size
 * @return Number of matches
 */
uint8_t fido2_storage_find_by_rp_resident(const uint8_t *rp_id_hash,
                                          uint8_t *out_slots, uint8_t max_slots);

/**
 * Find the discoverable credential for the same RP ID + User ID combination,
 * the one a new discoverable credential replaces.
 *
 * @param rp_id_hash SHA-256 of RP ID
 * @param user_id User handle
 * @param user_id_len Length of user handle
 * @return Slot index if found, -1 if not found
 */
int8_t fido2_storage_find_by_rp_user(const uint8_t *rp_id_hash,
                                      const uint8_t *user_id,
                                      uint8_t user_id_len);

/**
 * Check if slot contains a resident (discoverable) credential.
 */
bool fido2_storage_is_resident(uint8_t slot);

/**
 * Find slot by credential ID.
 *
 * @param cred_id Credential ID bytes
 * @param cred_id_len Credential ID length
 * @return Slot index, or -1 if not found
 */
int8_t fido2_storage_find_slot_by_cred_id(const uint8_t *cred_id, uint16_t cred_id_len);

/**
 * Verify credential ID belongs to slot.
 *
 * @param slot Logical slot index
 * @param cred_id Credential ID to verify
 * @return true if matches
 */
bool fido2_storage_verify_cred_id(uint8_t slot, const uint8_t *cred_id);

/**
 * Get credential ID for slot.
 *
 * @param slot Logical slot index
 * @param out_cred_id Output buffer (FIDO2_CRED_ID_LEN bytes)
 * @return true on success
 */
bool fido2_storage_get_cred_id(uint8_t slot, uint8_t *out_cred_id);

// ============================================================================
// Signing Operations (requires TROPIC01 access)
// ============================================================================

/**
 * Sign a message with the credential key (TROPIC01 hashes internally for ECDSA).
 * P-256 credentials return an ASN.1 DER ECDSA signature (WebAuthn, FIDO U2F),
 * Ed25519 credentials the raw 64-byte EdDSA signature (WebAuthn).
 *
 * @param slot Logical slot index
 * @param msg Raw message to sign (NOT a pre-computed hash!)
 * @param msg_len Length of message
 * @param signature Output signature, at least FIDO2_SIG_MAX_SIZE bytes
 * @param sig_len Output signature length
 * @return true on success
 */
bool fido2_storage_sign(uint8_t slot, const uint8_t *msg, uint16_t msg_len,
                        uint8_t *signature, uint8_t *sig_len);

/**
 * Encode a raw ECDSA P-256 signature (R || S, 64 bytes) as an ASN.1 DER Ecdsa-Sig-Value.
 *
 * @param raw_sig Raw signature
 * @param der_sig Output, at least FIDO2_SIG_MAX_SIZE bytes
 * @return Length of the DER signature
 */
uint8_t fido2_der_signature(const uint8_t *raw_sig, uint8_t *der_sig);

/**
 * Get public key for credential.
 *
 * @param slot Logical slot index
 * @param pubkey Output: P-256 X || Y (64 bytes) or Ed25519 key (32 bytes)
 * @return true on success
 */
bool fido2_storage_get_pubkey(uint8_t slot, uint8_t *pubkey);

/* --- authenticatorLargeBlobs (CTAP2.1) persistence, NVS blob. --- */

/**
 * Loads the stored large-blob array, or the canonical empty array if unset.
 *
 * @param out Output buffer.
 * @param max_len Output buffer capacity.
 * @param out_len Receives the array length.
 * @return true on success.
 */
bool fido2_storage_largeblob_get(uint8_t* out, uint16_t max_len, uint16_t* out_len);

/**
 * Persists the full serialized large-blob array.
 *
 * @param data Array bytes.
 * @param len Array length (1..1024).
 * @return ESP_OK, ESP_ERR_NVS_NOT_ENOUGH_SPACE when the storage is full, or another error.
 */
esp_err_t fido2_storage_largeblob_set(const uint8_t* data, uint16_t len);

/** @return Stored large-blob array length, or the empty-array length if unset. */
uint16_t fido2_storage_largeblob_length(void);

/* --- authenticatorConfig (CTAP2.1) persistent flags. --- */

/** @return true when alwaysUv is enabled. */
bool fido2_storage_get_always_uv(void);

/** Sets the alwaysUv flag. @return true on success. */
bool fido2_storage_set_always_uv(bool enabled);

/** @return true when enableEnterpriseAttestation switched enterprise attestation on. */
bool fido2_storage_get_enterprise_attestation(void);

/** Switches enterprise attestation. @return true when the state is stored. */
bool fido2_storage_set_enterprise_attestation(bool enabled);

/**
 * Replace the RP IDs that receive the minimum PIN length (minPinLength extension).
 *
 * @param rp_id_hashes SHA-256 of each RP ID
 * @param count 1 to FIDO2_MIN_PIN_RPIDS_MAX
 * @return true when stored
 */
bool fido2_storage_set_min_pin_rps(const uint8_t (*rp_id_hashes)[32], uint8_t count);

/** @return true when the RP receives the minimum PIN length. */
bool fido2_storage_min_pin_rp_listed(const uint8_t *rp_id_hash);

/** Erases all CTAP2.1 large-blob and config keys (used by factory reset). @return true when all are gone. */
bool fido2_storage_config_reset(void);

#ifdef __cplusplus
}
#endif

