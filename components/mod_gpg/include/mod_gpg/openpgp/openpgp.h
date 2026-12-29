/*
 * OpenPGP SmartCard Application for CDC Badge
 *
 * Based on pico-openpgp (https://github.com/polhenarejos/pico-openpgp)
 * Original: Copyright (c) 2022 Pol Henarejos, AGPLv3
 * Adapted for CDC Badge with TROPIC01 Secure Element
 *
 * This implementation follows OpenPGP 3.4.1 specification:
 * https://gnupg.org/ftp/specs/OpenPGP-smart-card-application-3.4.pdf
 */

#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "cdc_scard/applet.h"

#ifdef __cplusplus
extern "C" {
#endif

// OpenPGP Application ID (AID) - initialized dynamically in openpgp_init()
extern const uint8_t* OPENPGP_AID;
extern const uint8_t OPENPGP_AID_LEN;

// NOTE: ATR is defined in ccid.cpp and accessed via ccid_get_atr()
// Do not use OPENPGP_ATR - use ccid_get_atr() instead!

// Key slots
#define KEY_SIG         0xB6  // Signature key
#define KEY_DEC         0xB8  // Decryption key
#define KEY_AUT         0xA4  // Authentication key
#define KEY_ATT         0x81  // Attestation key (Yubico): signs statements that the others were generated here

// Yubico commands
#define OPENPGP_INS_SET_PIN_RETRIES 0xF2
#define OPENPGP_INS_ATTEST          0xFB  // Class 80

// PIN constraints: the PinManager limits (static_assert in openpgp.cpp)
#define OPENPGP_PW1_MIN_LEN 6
#define OPENPGP_PW3_MIN_LEN 8
#define OPENPGP_PIN_MAX_LEN 16

// Data Object tags (selected)
#define DO_AID              0x004F  // Application Identifier
#define DO_HIST_BYTES       0x5F52  // Historical bytes
#define DO_CARDHOLDER       0x0065  // Cardholder Related Data
#define DO_APP_RELATED      0x006E  // Application Related Data
#define DO_DISCRET_DO       0x0073  // Discretionary Data Objects
#define DO_EXT_CAP          0x00C0  // Extended Capabilities
#define DO_ALGO_SIG         0x00C1  // Algorithm Attributes: Signature
#define DO_ALGO_DEC         0x00C2  // Algorithm Attributes: Decryption
#define DO_ALGO_AUT         0x00C3  // Algorithm Attributes: Authentication
#define DO_ALGO_ATT         0x00DA  // Algorithm Attributes: Attestation (Yubico)
#define DO_PW_STATUS        0x00C4  // PW Status Bytes
#define DO_RC               0x00D3  // Resetting Code (optional, see OpenPGP 3.4.1 §4.4.3.12)
#define DO_FP_SIG           0x00C7  // Fingerprint Signature key
#define DO_FP_DEC           0x00C8  // Fingerprint Decryption key
#define DO_FP_AUT           0x00C9  // Fingerprint Authentication key
#define DO_FP_ATT           0x00DB  // Fingerprint Attestation key (Yubico)
#define DO_CA_FP_1          0x00CA  // CA Fingerprint 1
#define DO_CA_FP_2          0x00CB  // CA Fingerprint 2
#define DO_CA_FP_3          0x00CC  // CA Fingerprint 3
#define DO_CA_FP_4          0x00DC  // CA Fingerprint 4, attestation key (Yubico)
// Per OpenPGP Smart Card 3.4.1 §4.4.3.10:
//   CD = concatenation of the generation dates (read-only)
//   CE = date of generation of SIG key (writable, 4-byte big-endian)
//   CF = date of generation of DEC key
//   D0 = date of generation of AUT key
// Earlier versions of this code used CD/CE/CF which is the per-key time table
// from older OpenPGP revisions; gpg-card 2.5+ follows the 3.4.1 layout and
// rejects every key-generation handshake when the tags are off by one.
#define DO_GEN_TIME_ALL     0x00CD  // Concatenated SIG||DEC||AUT||ATT (16 bytes, read-only)
#define DO_GEN_TIME_SIG     0x00CE  // Generation time: Signature
#define DO_GEN_TIME_DEC     0x00CF  // Generation time: Decryption
#define DO_GEN_TIME_AUT     0x00D0  // Generation time: Authentication
#define DO_GEN_TIME_ATT     0x00DD  // Generation time: Attestation (Yubico)
#define DO_SIG_COUNT        0x0093  // Digital Signature Counter
#define DO_URL              0x5F50  // URL for public key retrieval
#define DO_LOGIN            0x005E  // Login data
#define DO_NAME             0x005B  // Name (Cardholder)
#define DO_LANG_PREF        0x5F2D  // Language preference
#define DO_SEX              0x5F35  // Sex
#define DO_KEY_INFO         0x00DE  // Key Information
#define DO_SEC_TPL          0x007A  // Security Support Template
#define DO_KDF              0x00F9  // KDF (Key Derivation Function)
#define DO_ALGO_INFO        0x00FA  // Algorithm Information
#define DO_AES_KEY          0x00D5  // AES key for PSO:DECIPHER / PSO:ENCIPHER
#define DO_CARDHOLDER_CERT  0x7F21  // Cardholder Certificate, one per key role (SELECT DATA)
#define DO_ATT_CERT         0x00FC  // Certificate of the attestation key (Yubico)
#define DO_EXT_LENGTH       0x7F66  // Extended length information (OpenPGP 3.4.1 §4.1.3.1)
#define DO_GEN_FEATURE      0x7F74  // General feature management (OpenPGP 3.4.1 §4.1.3.2)
#define DO_UIF_SIG          0x00D6  // User interaction flag, signature (OpenPGP 3.4.1 §4.4.3.6, uif.h)
#define DO_UIF_DEC          0x00D7  // User interaction flag, decryption
#define DO_UIF_AUT          0x00D8  // User interaction flag, authentication
#define DO_UIF_ATT          0x00D9  // User interaction flag, attestation key (Yubico)

// Status Words (SW1-SW2)
#define SW_OK                           0x9000
#define SW_FILE_TERMINATED              0x6285
#define SW_WRONG_LENGTH                 0x6700
#define SW_SECURITY_NOT_SATISFIED       0x6982
#define SW_AUTH_METHOD_BLOCKED          0x6983
#define SW_CONDITIONS_NOT_SATISFIED     0x6985
#define SW_WRONG_DATA                   0x6A80
#define SW_FILE_NOT_FOUND               0x6A82
#define SW_INCORRECT_P1P2               0x6A86
#define SW_REFERENCED_DATA_NOT_FOUND    0x6A88
#define SW_WRONG_P1P2                   0x6B00
#define SW_INS_NOT_SUPPORTED            0x6D00
#define SW_CLA_NOT_SUPPORTED            0x6E00
#define SW_UNKNOWN                      0x6F00
#define SW_NOT_ENOUGH_SPACE             0x6A84

// The functions below may be called from any task. They share one lock with
// the CCID path; while the main task holds it, APDUs are answered with 6F00.

// Initialize OpenPGP application
bool openpgp_init(void);

// Process incoming APDU command
// Returns response length (including SW1-SW2)
int openpgp_process_apdu(const uint8_t *cmd, size_t cmd_len,
                         uint8_t *resp, size_t resp_max);

// Check if OpenPGP application is selected
bool openpgp_is_selected(void);

// Applet descriptor for scard_register_applet() (AID = 6-byte OpenPGP RID)
const scard_applet_t *openpgp_applet(void);

// Get current signature count
uint32_t openpgp_get_sig_count(void);

// User id of the own OpenPGP key: printable UTF-8 of at most
// OPENPGP_USER_ID_MAX - 1 bytes, persisted with the card state and separate
// from the cardholder name (DO 5B). Keys generated through the card interface
// (gpg --card-edit generate) store none; for them the user id is the
// cardholder name as "Given Names Surname" (cardholder_name_to_uid()), empty
// while that name is unset.
#define OPENPGP_USER_ID_MAX 64
size_t openpgp_get_user_id(char *out, size_t out_size);

/**
 * \brief Generates SIG, DEC and AUT keys on the card and records their
 *        fingerprints, the generation time and the curve in one stored state.
 *
 * The new keys are stored next to the old ones and replace them only when
 * that state is stored; if anything fails before, the old keys stay in use.
 * Refused while the supply cannot carry the replacement. Reports the outcome
 * to the badge user (feedback_report.h).
 * \param curve `CDC_CURVE_ED25519` or `CDC_CURVE_P256` for SIG and AUT; DEC is P-256.
 * \param user_id User id of the new key, also copied (cut to 39 bytes) into
 *        the cardholder name; `nullptr` or empty keeps both.
 * \return `true` once the new keys are in use.
 */
bool openpgp_generate_keys(uint8_t curve, const char *user_id);

/**
 * \brief Reads the public point of the DEC key (P-256, 0x04 || X || Y)
 *        without unsealing its private key.
 * \return `false` without a DEC key or for another algorithm.
 */
bool openpgp_get_dec_pubkey(uint8_t *pub65);

/** \brief Curve (`CDC_CURVE_*`) of KEY_SIG, KEY_DEC, KEY_AUT or KEY_ATT; not valid for an RSA key. */
uint8_t openpgp_get_curve(uint8_t key_type);

/**
 * \brief Whether the badge itself can export and send the public key: SIG on
 *        Ed25519 or P-256, DEC not on P-384 or X25519. An RSA DEC key is left
 *        out of the export.
 */
bool openpgp_own_key_exportable(void);

/** \brief Modulus size of the SIG key when its role is RSA, 0 for an ECC role. */
uint16_t openpgp_rsa_sig_bits(void);

/** \brief Longest public exponent of an RSA key the card returns, in bytes. */
#define OPENPGP_RSA_E_MAX 8

/**
 * \brief Reads the public part of the RSA SIG key (big-endian, no leading
 *        zero bytes). Unseals the private key for the call.
 * \param n Modulus buffer of `n_cap` bytes.
 * \param e Exponent buffer.
 * \return `false` without a readable RSA SIG key.
 */
bool openpgp_rsa_sig_public(uint8_t *n, size_t n_cap, size_t *n_len,
                            uint8_t e[OPENPGP_RSA_E_MAX], size_t *e_len);

/**
 * \brief Signs a DigestInfo with the RSA SIG key (PKCS#1 v1.5) for a
 *        certification the badge user confirmed. Counts in the signature
 *        counter like PSO:CDS. The confirmation is the touch a user
 *        interaction flag asks for.
 * \param fp V4 fingerprint of the key that has to sign; `false` when the
 *        card holds another SIG key.
 * \param sig Signature buffer of `sig_cap` bytes; receives n_bits/8 bytes.
 */
bool openpgp_rsa_sig_sign(const uint8_t fp[20], const uint8_t *digestinfo, size_t di_len,
                          uint8_t *sig, size_t sig_cap, size_t *sig_len);

// Wipe all persistent OpenPGP state: keys (SIG, DEC, AUT, RSA, AES),
// fingerprints, generation times, cardholder data and certificate, signature
// counter, RC, selected curves, PINs. Used by ACTIVATE FILE (APDU 0x44) and
// the GPG_RESET serial command.
// Returns false if a key, the certificate or PW1/PW3 could not be reset or
// the state could not be stored. Reports the outcome to the badge user
// (feedback_report.h).
bool openpgp_factory_reset(void);

// openpgp_factory_reset() for a card command, which must not wait for the main
// task: returns false without a change while the main task uses the card.
bool openpgp_try_factory_reset(void);

/** \brief What a touch confirmation of the applet is for (TouchConfirm reason). */
typedef enum {
    OPENPGP_TOUCH_KEY,        /**< An operation with the key in keyRef (UIF set). */
    OPENPGP_TOUCH_UIF_LOWER,  /**< PUT DATA lowers the UIF of the key in keyRef. */
    OPENPGP_TOUCH_RESET,      /**< TERMINATE DF: the card reset that follows erases every key. */
} openpgp_touch_reason_t;

/**
 * \brief User interaction flag of a key (uif.h mode, DOs D6 to D8).
 * \param key_type One of KEY_SIG, KEY_DEC, KEY_AUT.
 */
uint8_t openpgp_get_uif(uint8_t key_type);

/**
 * \brief `true` while the KDF-DO is active: PW1 and PW3 are then hashes that
 *        only the host computes, so a PIN typed on the badge never matches.
 */
bool openpgp_kdf_active(void);

/**
 * \brief Sets the user interaction flag of a key from the badge menu: the
 *        same rules as PUT DATA (uif_change()), without its touch; the menu
 *        asks the user to confirm a flag that asks less often or is permanent.
 *        Reports the outcome to the badge user as a policy change
 *        (feedback_report.h).
 * \param key_type One of KEY_SIG, KEY_DEC, KEY_AUT.
 * \param mode New mode (uif.h).
 * \return `false` for a permanent current flag, an invalid mode or a storage
 *         failure.
 */
bool openpgp_set_uif(uint8_t key_type, uint8_t mode);

/**
 * \brief Reads the stored OpenPGP v4 fingerprint for a key role.
 * \param key_type One of KEY_SIG, KEY_DEC, KEY_AUT.
 * \param fp_out 20-byte output buffer.
 * \return true on success.
 */
bool openpgp_get_fingerprint(uint8_t key_type, uint8_t *fp_out);

/**
 * \brief Reports whether any of the SIG / DEC / AUT roles has a non-zero
 *        fingerprint configured. Acts as the canonical "card has keys" check.
 */
bool openpgp_has_any_key(void);

/**
 * \brief Copies the cardholder name (OpenPGP DO 0x5B) into the caller buffer.
 *        Format is gpg's "Surname<<Firstname" or empty when unset.
 * \return number of bytes copied (excluding null terminator).
 */
size_t openpgp_get_cardholder_name(char *out, size_t out_size);

/**
 * \brief Returns the stored Unix timestamp of key generation, or 0 when unset.
 * \param key_type One of KEY_SIG, KEY_DEC, KEY_AUT.
 */
uint32_t openpgp_get_gen_time(uint8_t key_type);

#ifdef __cplusplus
}

#include "cdc_views/TouchConfirm.h"

/**
 * \brief Touch confirmation the applet waits for under a user interaction
 *        flag (reason: openpgp_touch_reason_t, keyRef: KEY_SIG, KEY_DEC or
 *        KEY_AUT); GpgModule shows its prompts on the main task.
 */
cdc::ui::TouchConfirm& openpgp_touch();

#include "cdc_core/ISshKeySource.h"

/**
 * \brief Counts the card states applied so far; changes with every key,
 *        attribute, KDF or lifecycle change. Lock-free.
 */
uint32_t openpgp_state_generation(void);

/**
 * \brief The AUT key as an SSH login key: an Ed25519 key in the secure
 *        element. No key while the card is terminated or a KDF-DO is active
 *        (PW1 is then a host-side hash a keypad PIN cannot match). Takes the
 *        state lock only when it is free, so a waiting USB command goes on.
 * \return 1 with `key` filled (pinBlocked not set), 0 without such a key,
 *         -1 while the card state is busy.
 */
int openpgp_ssh_aut_key(cdc::core::SshKey *key);

/**
 * \brief Signs an SSH userauth request with the AUT key after checking PW1.
 *
 * PW1 is checked through its shared retry counter, as VERIFY does; a wrong
 * PW1 also ends the PW1 access status of the card session. A correct PW1
 * authorizes this signature only and sets no access status. The caller has
 * asked the badge user, which is the touch a user interaction flag asks for.
 * Takes the state lock only when it is free; FAILED, with PW1 unchecked,
 * while the card state is busy.
 * \param pub The listed 32-byte Ed25519 key; FAILED when the AUT key differs.
 */
cdc::core::SshSignStatus openpgp_ssh_aut_sign(const uint8_t *pub, const char *pin,
                                              const uint8_t *msg, size_t len, uint8_t sig[64],
                                              uint8_t *retries_left);
#endif
