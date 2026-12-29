// FIDO2/WebAuthn Module
// Main interface for credential management and user presence

#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "cdc_core/feedback_report.h"

#ifdef __cplusplus
extern "C" {
#endif

// ============================================================================
// Constants
// ============================================================================

#define FIDO2_MAX_CREDENTIALS   32      // Max ECC slots (runtime range provided by module registry)
#define FIDO2_RP_ID_MAX_LEN     64
#define FIDO2_USER_ID_MAX_LEN   64
#define FIDO2_USER_NAME_MAX_LEN 65      // user.name and user.displayName: 64 bytes (WebAuthn 6.4.1) and NUL
#define FIDO2_CRED_ID_LEN       64      // Credential ID length
#define FIDO2_LARGE_BLOB_KEY_LEN 32     // largeBlobKey per credential (CTAP 2.1 12.3)
#define FIDO2_CRED_RANDOM_LEN   32      // CredRandomWithUV / CredRandomWithoutUV per credential (CTAP 2.1 12.5)
#define FIDO2_MIN_PIN_RPIDS_MAX 8       // RP IDs of setMinPINLength (maxRPIDsForSetMinPINLength)
#define FIDO2_CRED_PROTECT_UV_REQUIRED 3 // credProtect userVerificationRequired

// Curve identifiers
#define CDC_CURVE_ED25519 0
#define CDC_CURVE_P256    1

// ============================================================================
// Types
// ============================================================================

typedef enum {
    FIDO2_UP_PENDING = 0,   // Waiting for user
    FIDO2_UP_APPROVED,      // User approved
    FIDO2_UP_DENIED,        // User denied
    FIDO2_UP_TIMEOUT        // Timeout waiting for user
} fido2_user_presence_result_t;

typedef enum {
    FIDO2_ACTION_REGISTER = 0,  // makeCredential, new credential
    FIDO2_ACTION_AUTHENTICATE,  // getAssertion
    FIDO2_ACTION_SELECT,        // Device selection (authenticatorSelection 0x0B, browser probe RP IDs) - user presence only, no PIN
    FIDO2_ACTION_OVERWRITE,     // makeCredential replacing an existing resident credential
    FIDO2_ACTION_RESET          // authenticatorReset: deletes every credential
} fido2_action_t;

#ifdef __DOXYGEN__
namespace cdc::mod_fido2 {
#endif

// Credential info (for listing - no private key data)
typedef struct {
    uint8_t slot;                           // Logical slot index of the FIDO2 range
    char rp_id[FIDO2_RP_ID_MAX_LEN];        // Relying Party ID (e.g., "github.com" or "ssh:server")
    uint8_t rp_id_hash[32];                 // SHA-256 of RP ID
    char user_name[FIDO2_USER_NAME_MAX_LEN]; // user.name
    char display_name[FIDO2_USER_NAME_MAX_LEN]; // user.displayName
    uint8_t user_id[FIDO2_USER_ID_MAX_LEN]; // User handle
    uint8_t user_id_len;
    uint32_t sign_count;                    // Per-credential counter
    bool resident_key;                      // Is discoverable credential
    uint8_t cred_protect;                   // Credential protection level
    uint8_t curve;                          // CDC_CURVE_P256 or CDC_CURVE_ED25519
} fido2_credential_info_t;

#ifdef __DOXYGEN__
} // namespace cdc::mod_fido2
#endif

// User presence callback type.
typedef fido2_user_presence_result_t (*fido2_user_presence_cb_t)(
    const char *rp_id,
    fido2_action_t action,
    const char *user_name,
    bool identifies_badge
);

// ============================================================================
// Initialization
// ============================================================================

/**
 * Initialize FIDO2 module.
 * Loads the credential records from the secure element and starts the
 * processing task, which stays idle until fido2_transport_enable(true).
 *
 * @return true on success
 */
bool fido2_init(void);

/**
 * \brief Starts or stops packet processing for the registered FIDO HID interface.
 *
 * Disabling makes the processing task drop every channel, pending response
 * and per-host CTAP2 state and sleep until it is enabled again.
 *
 * \param enabled `true` once the interface is registered, `false` before it is unregistered.
 */
void fido2_transport_enable(bool enabled);

/**
 * \brief Disables the transport and waits until the processing task has
 *        finished the request in progress and sleeps.
 * \return `true` once the task sleeps, `false` if it is still busy after the
 *         wait limit.
 */
bool fido2_transport_quiesce(void);

/**
 * \brief Returns whether the running HID request can still reach its host: the
 *        interface is registered and the USB configuration is the one the
 *        request arrived in.
 */
bool fido2_transport_valid(void);

/**
 * \brief Wakes the processing task for a CCID request queued by the FIDO applet.
 */
void fido2_wake(void);

/**
 * Set user presence callback.
 * Called when authentication requires user confirmation. Set it before
 * fido2_init(); without a callback every request is denied.
 *
 * @param cb Callback function
 */
void fido2_set_user_presence_callback(fido2_user_presence_cb_t cb);

/**
 * Request user presence (called from CTAP2).
 * Invokes the registered callback; FIDO2_UP_DENIED without one.
 *
 * @param rp_id Relying party identifier
 * @param action Registration or authentication
 * @param user_name User display name (optional, may be NULL)
 * @param identifies_badge The registration returns an enterprise attestation: the prompt warns of it
 * @return User presence result
 */
fido2_user_presence_result_t fido2_request_user_presence(
    const char *rp_id,
    fido2_action_t action,
    const char *user_name,
    bool identifies_badge
);

/**
 * Reports the outcome of a FIDO2 operation on the badge (feedback_report.h).
 *
 * @param op Operation
 * @param ok Outcome
 * @param rp_id Relying party shown as the detail, NULL for none; a long ID keeps its end
 */
void fido2_report(feedback_op_t op, bool ok, const char *rp_id);

// ============================================================================
// Credential Management
// ============================================================================

/**
 * Get number of stored credentials.
 */
uint8_t fido2_get_credential_count(void);

/**
 * Get credential info by index.
 *
 * @param index Credential index (0 to count-1)
 * @param info Output structure
 * @return true if credential exists
 */
bool fido2_get_credential_info(uint8_t index, fido2_credential_info_t *info);

/**
 * Find credential by RP ID hash.
 *
 * @param rp_id_hash SHA-256 of RP ID (32 bytes)
 * @param out_indices Array to store matching indices
 * @param max_indices Maximum number of indices to return
 * @return Number of matching credentials
 */
uint8_t fido2_find_credentials_by_rp(const uint8_t *rp_id_hash,
                                      uint8_t *out_indices, uint8_t max_indices);

/**
 * Delete credential by slot and report the outcome (FEEDBACK_OP_KEY_DELETE).
 *
 * @param slot Logical slot index of the FIDO2 range
 * @return true on success
 */
bool fido2_delete_credential(uint8_t slot);

/**
 * Factory reset - delete every FIDO2 key and record slot, the large-blob
 * array and the authenticatorConfig settings. Ends every authenticator state on
 * every transport and cancels the running request. Safe to call from any task.
 *
 * @return false when a slot or setting could not be deleted
 */
bool fido2_factory_reset(void);

/**
 * \brief Records a host configuration; the first one after USB input power
 *        returned allows authenticatorReset for 10 s.
 */
void fido2_note_usb_connect(void);

/**
 * \brief Records that USB input power was lost (cable removed).
 */
void fido2_note_usb_power_lost(void);

/**
 * \brief Takes the smart card out of the reader for a few seconds and allows
 *        authenticatorReset for 10 s after it is back (badge menu, main task).
 */
void fido2_reinsert_card(void);

/**
 * \brief Returns whether authenticatorReset is currently allowed: within 10 s
 *        after boot, after the first host configuration following a cable
 *        change or after fido2_reinsert_card().
 * \return `true` if a reset may proceed.
 */
bool fido2_reset_window_open(void);

// ============================================================================
// Status
// ============================================================================

/**
 * Check if FIDO2 module is initialized.
 */
bool fido2_is_initialized(void);

/**
 * Get available credential slots.
 */
uint8_t fido2_get_available_slots(void);

#ifdef __cplusplus
}
#endif

