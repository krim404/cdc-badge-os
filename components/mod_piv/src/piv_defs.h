/*
 * PIV applet shared definitions: AIDs, instruction/tag constants, status
 * words, on-card state, and the hardware backend seam.
 *
 * The APDU state machine (piv_applet.cpp) is deliberately free of any
 * secure-element, mbedtls, NVS or PinManager dependency. Every hardware or
 * crypto side effect goes through piv_backend_t, so the state machine can be
 * unit-tested on the host with injected fakes.
 */

#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "cdc_scard/applet.h"
#include "cdc_scard/mgmt.h"

#ifdef __cplusplus
extern "C" {
#endif

// --- PIV application identifier (NIST SP 800-73-4) -------------------------
// Full AID: RID A0 00 00 03 08, application 00 00 10 00, version 01 00. A
// SELECT naming any leading part of it from the RID on selects PIV.
#define PIV_AID_LEN 11

// --- Instructions ----------------------------------------------------------
#define PIV_INS_SELECT              0xA4
#define PIV_INS_GET_DATA            0xCB
#define PIV_INS_VERIFY              0x20
#define PIV_INS_CHANGE_REFERENCE    0x24
#define PIV_INS_RESET_RETRY         0x2C
#define PIV_INS_GENERAL_AUTH        0x87
#define PIV_INS_GENERATE_KEYPAIR    0x47
#define PIV_INS_PUT_DATA            0xDB
#define PIV_INS_GET_RESPONSE        0xC0
// SELECT parameters: P1 select by DF name, P2 first or only occurrence.
#define PIV_SELECT_BY_DF_NAME       0x04
#define PIV_SELECT_FIRST            0x00
// Yubico PIV extensions (yubikit, yubikey.rs, yubico-piv-tool).
#define PIV_INS_GET_METADATA        0xF7
#define PIV_INS_GET_SERIAL          0xF8
#define PIV_INS_ATTEST              0xF9
#define PIV_INS_SET_PIN_RETRIES     0xFA
#define PIV_INS_RESET               0xFB
#define PIV_INS_GET_VERSION         0xFD
#define PIV_INS_IMPORT_KEY          0xFE
#define PIV_INS_SET_MGMT_KEY        0xFF

// GET VERSION answer: the shared Yubico version (5.4.3). Hosts need major 5
// to accept the card and read the serial; below 5.7 their default management
// key is 3DES.
#define PIV_VERSION_MAJOR SCARD_YK_VERSION_MAJOR
#define PIV_VERSION_MINOR SCARD_YK_VERSION_MINOR
#define PIV_VERSION_PATCH SCARD_YK_VERSION_PATCH

// GET SERIAL answer length (big-endian serial number).
#define PIV_SERIAL_LEN 4

// --- Key references ---------------------------------------------------------
#define PIV_KEY_9A 0x9A  // PIV Authentication
#define PIV_KEY_9C 0x9C  // Digital Signature
#define PIV_KEY_9D 0x9D  // Key Management (software key, ECDH)
#define PIV_KEY_9E 0x9E  // Card Authentication
#define PIV_KEY_9B 0x9B  // Management key
#define PIV_KEY_PIN 0x80 // Application PIN reference (VERIFY P2)
#define PIV_KEY_PUK 0x81 // PUK reference; this card has none and reports it blocked
// Retired key management keys 82..95; a build provides the first
// piv_backend_t::retired_keys of them, as software P-256 keys like 9D.
#define PIV_KEY_RETIRED_FIRST 0x82
#define PIV_RETIRED_KEYS_MAX  20
// Key slots in table order: 9A, 9C, 9D, 9E, then the retired slots.
#define PIV_STANDARD_KEYS 4
#define PIV_KEY_SLOTS_MAX (PIV_STANDARD_KEYS + PIV_RETIRED_KEYS_MAX)

// VERIFY: P1 00 verifies or queries, FF resets the security status. The PIN
// field is 8 bytes: ASCII digits, padded with FF. The application PIN is the
// badge PIN, so its digit range is the badge PIN's (PinManager BADGE_PIN_MIN
// to the field length).
#define PIV_VERIFY_P1        0x00
#define PIV_VERIFY_P1_RESET  0xFF
#define PIV_PIN_FIELD_LEN    8
#define PIV_PIN_MIN_DIGITS   4
#define PIV_PIN_PAD          0xFF
// CHANGE REFERENCE DATA: P1 00, data = current PIN field || new PIN field.
#define PIV_CHANGE_REF_P1    0x00

// --- Yubico GET METADATA tags ------------------------------------------------
#define PIV_META_ALGORITHM  0x01
#define PIV_META_POLICY     0x02
#define PIV_META_ORIGIN     0x03
#define PIV_META_PUBLIC_KEY 0x04
#define PIV_META_IS_DEFAULT 0x05
#define PIV_META_RETRIES    0x06  // total, remaining
#define PIV_ORIGIN_NONE      0x00  // slot never held a key (state only)
#define PIV_ORIGIN_GENERATED 0x01
#define PIV_ORIGIN_IMPORTED  0x02

// --- PIN and touch policies (Yubico GENERATE tags AA / AB) -----------------
#define PIV_PIN_POLICY_DEFAULT   0x00  // slot default (piv_objects.h)
#define PIV_PIN_POLICY_NEVER     0x01
#define PIV_PIN_POLICY_ONCE      0x02  // once per session
#define PIV_PIN_POLICY_ALWAYS    0x03  // VERIFY before every operation
#define PIV_TOUCH_POLICY_DEFAULT 0x00
#define PIV_TOUCH_POLICY_NEVER   0x01
#define PIV_TOUCH_POLICY_ALWAYS  0x02  // touch before every operation
#define PIV_TOUCH_POLICY_CACHED  0x03  // one touch covers ui::TouchConfirm::kCacheMs
// Stored policy pair: [PIV_POLICY_PIN], [PIV_POLICY_TOUCH].
#define PIV_POLICY_PIN   0
#define PIV_POLICY_TOUCH 1
#define PIV_POLICY_LEN   2

// --- Crypto algorithm identifiers ------------------------------------------
#define PIV_ALG_ECC_P256 0x11
#define PIV_ALG_TDES     0x03
#define PIV_ALG_AES128   0x08
#define PIV_ALG_AES192   0x0A
#define PIV_ALG_AES256   0x0C

// Management key 9B: 3DES (24-byte key, 8-byte block; factory default
// 0102030405060708 three times), AES-128 or AES-256 (16-byte block). The
// ESP32-S3 AES accelerator has no AES-192, so AES-192 keys are refused.
#define PIV_MGMT_KEY_MAX   32
#define PIV_MGMT_BLOCK_MAX 16
// SET MANAGEMENT KEY: P1 FF, P2 FF (no touch) or FE (touch required).
#define PIV_SET_MGMT_P1       0xFF
#define PIV_SET_MGMT_NO_TOUCH 0xFF
#define PIV_SET_MGMT_TOUCH    0xFE

// Largest stored data object (value of tag 53), as on YubiKey 4 and 5.
#define PIV_OBJECT_MAX 3049
// Command and response buffers: one object plus its GET / PUT DATA framing
// (5C 03 <tag>, 53 82 <len>).
#define PIV_OBJECT_IO_MAX (PIV_OBJECT_MAX + 16)

// --- BER-TLV tags -----------------------------------------------------------
#define PIV_TAG_APT          0x61
#define PIV_TAG_AID          0x4F
#define PIV_TAG_ALLOC_AUTH   0x79
#define PIV_TAG_APP_LABEL    0x50
#define PIV_TAG_ALG_ID       0xAC
#define PIV_TAG_DATA_OBJECT  0x53
#define PIV_TAG_TAG_LIST     0x5C
#define PIV_TAG_DISCOVERY    0x7E
#define PIV_TAG_DYN_AUTH     0x7C
#define PIV_TAG_WITNESS      0x80
#define PIV_TAG_CHALLENGE    0x81
#define PIV_TAG_RESPONSE     0x82
#define PIV_TAG_EXP          0x85  // ECDH peer public point
#define PIV_TAG_PUBKEY       0x7F49
#define PIV_TAG_PUBKEY_POINT 0x86
#define PIV_TAG_EC_PRIVATE   0x06  // IMPORT KEY: P-256 private scalar
#define PIV_EC_SCALAR_LEN    32
#define PIV_TAG_PIN_POLICY   0xAA
#define PIV_TAG_TOUCH_POLICY 0xAB

// --- Status words -----------------------------------------------------------
#define PIV_SW_OK               0x9000
#define PIV_SW_MORE_DATA        0x6100  // low byte carries remaining length
#define PIV_SW_WRONG_LENGTH     0x6700
#define PIV_SW_SECURITY_STATUS  0x6982
#define PIV_SW_AUTH_BLOCKED     0x6983
#define PIV_SW_CONDITIONS       0x6985  // conditions of use not satisfied
#define PIV_SW_DATA_INVALID     0x6A80
#define PIV_SW_FILE_NOT_FOUND   0x6A82
#define PIV_SW_INCORRECT_P1P2   0x6A86
#define PIV_SW_NO_SPACE         0x6A84
#define PIV_SW_REF_NOT_FOUND    0x6A88
#define PIV_SW_WRONG_P1P2       0x6B00  // key reference not on this card
#define PIV_SW_INS_NOT_SUPPORTED 0x6D00
#define PIV_SW_CLA_NOT_SUPPORTED 0x6E00
#define PIV_SW_PIN_RETRIES      0x63C0  // low nibble = remaining retries

// --- On-card PIV state (persisted by the backend) --------------------------
typedef struct {
    uint8_t version;                     // Layout version (1)
    uint8_t mgmt_alg;                    // PIV_ALG_TDES or PIV_ALG_AES128/256 for key 9B
    uint8_t mgmt_is_default;             // 1 while the factory default key stands
    uint8_t mgmt_touch;                  // 1 when authentication with 9B needs a touch
    uint8_t mgmt_key[PIV_MGMT_KEY_MAX];  // pivMgmtKeyLen(mgmt_alg) bytes used
    uint8_t guid[16];                    // CHUID GUID (random, non-zero)
    uint8_t ccc_id[14];                  // CCC card identifier (random)
    uint8_t serial[PIV_SERIAL_LEN];      // GET SERIAL value (random, non-zero)
    // Policies and origin (PIV_ORIGIN_*) of the keys, indexed by
    // pivKeyIndex(); all zero while a slot never held a key.
    uint8_t key_policy[PIV_KEY_SLOTS_MAX][PIV_POLICY_LEN];
    uint8_t key_origin[PIV_KEY_SLOTS_MAX];
} piv_state_t;

// Outcome of a PIN change (piv_backend_t::pin_change).
typedef enum {
    PIV_PIN_CHANGED,       // new PIN stored
    PIV_PIN_WRONG,         // current PIN wrong, one retry consumed
    PIV_PIN_NEW_REJECTED,  // new PIN not allowed, no retry consumed
    PIV_PIN_CHANGE_FAILED, // not stored (storage error or PIN input blocked)
} piv_pin_change_t;

// What a touch confirmation is for (piv_backend_t::touch_confirm).
typedef enum {
    PIV_TOUCH_KEY,    // a private key operation; key_ref names the key
    PIV_TOUCH_MGMT,   // authentication with the management key
    PIV_TOUCH_RESET,  // RESET of the application
} piv_touch_reason_t;

// --- Hardware / crypto backend seam ----------------------------------------
// All pointers must be set before the applet is registered. On the target the
// real implementation lives in piv_keys.cpp; host tests inject fakes.
typedef struct {
    // Key operations. key_ref is 9A, 9C, 9D, 9E or one of the retired_keys
    // slots from PIV_KEY_RETIRED_FIRST on.
    bool (*key_present)(uint8_t key_ref);
    // Sign a 32-byte digest, output raw R||S (64 bytes).
    bool (*key_sign)(uint8_t key_ref, const uint8_t digest[32], uint8_t sig_rs[64]);
    // Generate a fresh P-256 key, output uncompressed public point (65 bytes),
    // and store its PIN and touch policy (never PIV_*_POLICY_DEFAULT).
    bool (*key_generate)(uint8_t key_ref, uint8_t pin_policy, uint8_t touch_policy,
                         uint8_t pub_out[65]);
    // Store an imported P-256 private scalar (32 bytes, big-endian) and its
    // policies. False for a scalar outside [1, n-1] or a storage failure.
    bool (*key_import)(uint8_t key_ref, const uint8_t scalar[PIV_EC_SCALAR_LEN], uint8_t pin_policy,
                       uint8_t touch_policy);
    // Read the uncompressed public point of an existing key (65 bytes).
    bool (*key_pubkey)(uint8_t key_ref, uint8_t pub_out[65]);
    // ECDH: shared_x = X(d * peer_point). peer_point is 65 bytes. Software
    // keys (9D and the retired slots) only.
    bool (*key_ecdh)(uint8_t key_ref, const uint8_t peer_point[65], uint8_t shared_x[32]);

    // Application PIN (mapped to the badge PIN on target).
    bool (*pin_verify)(const char* pin);
    // Replaces the application PIN; the current PIN counts like pin_verify.
    // Reports the change to the badge user (cdc_core/feedback_report.h)
    // unless it answers PIV_PIN_NEW_REJECTED.
    piv_pin_change_t (*pin_change)(const char* current_pin, const char* new_pin);
    uint8_t (*pin_retries)(void);
    uint8_t (*pin_retries_max)(void);
    bool (*pin_blocked)(void);
    // Changes with every wrong application PIN and every PIN change, on any
    // input path; a verified PIN is valid only while it stays the same.
    uint32_t (*pin_epoch)(void);

    // Management-key block cipher: out = ENC(mgmt_key, in) in ECB mode, one
    // block of pivMgmtBlockLen(mgmt_alg) bytes.
    bool (*mgmt_encrypt)(const uint8_t* in, uint8_t* out);
    // Replace the management key (INS FF); key_len is pivMgmtKeyLen(alg).
    // Clears the default flag and stores whether authentication needs a touch.
    bool (*mgmt_set_key)(uint8_t alg, const uint8_t* key, uint8_t key_len, bool touch);

    // Asks the user to confirm on the badge and waits for the answer (on
    // target: a prompt on the display, confirmed with a key). cached: a touch
    // confirmed shortly before answers without a prompt. False when declined
    // or not answered in time.
    bool (*touch_confirm)(piv_touch_reason_t reason, uint8_t key_ref, bool cached);

    // Replaces the stored touch policy of an existing key (PIV_TOUCH_POLICY_*,
    // never DEFAULT).
    bool (*key_set_touch)(uint8_t key_ref, uint8_t touch_policy);

    // Persisted state; the management key field comes back zeroed.
    bool (*state_load)(piv_state_t* out);

    // Stored data objects (pivObjectKind() PIV_OBJECT_STORED*) keyed by their
    // tag. object_load returns the length written, or -1 when absent, longer
    // than out_max or unreadable. object_store with len 0 deletes the object.
    int  (*object_load)(uint32_t object_tag, uint8_t* out, size_t out_max);
    bool (*object_store)(uint32_t object_tag, const uint8_t* data, size_t len);

    // RESET: erases every key and stored object, restores the default
    // management key and draws new CHUID and CCC identifiers; the serial stays.
    bool (*reset)(void);

    // Random bytes (strict TRNG on target).
    bool (*rng)(uint8_t* buf, size_t len);

    // Number of retired key slots this build provides (1..PIV_RETIRED_KEYS_MAX).
    uint8_t retired_keys;
} piv_backend_t;

// Install the backend. Must be called before scard_register_applet.
void piv_set_backend(const piv_backend_t* backend);

// Applet descriptor for the dispatcher.
const scard_applet_t* piv_applet(void);

// Touch policy of the key in key_ref, PIV_TOUCH_POLICY_DEFAULT when the slot
// holds no key. Caller holds the dispatcher lock (scard_run_exclusive) unless
// it runs inside an applet callback.
uint8_t piv_key_touch_policy(uint8_t key_ref);

// True when next asks for a touch more often than current: never < cached <
// always. A policy bound to a key may only become stricter.
bool piv_touch_policy_stricter(uint8_t current, uint8_t next);

// Makes the touch policy of an existing key stricter and stores it; the
// badge menu calls it. Reports the outcome to the badge user as a policy
// change (cdc_core/feedback_report.h). False without a key, for a policy that
// is not stricter, or when it was not stored. Same locking as
// piv_key_touch_policy().
bool piv_raise_touch_policy(uint8_t key_ref, uint8_t policy);

#ifdef __cplusplus
}
#endif
