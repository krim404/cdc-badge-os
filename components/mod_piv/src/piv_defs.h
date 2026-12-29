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
#define PIV_INS_MOVE_KEY            0xF6
#define PIV_INS_GET_METADATA        0xF7
#define PIV_INS_GET_SERIAL          0xF8
#define PIV_INS_ATTEST              0xF9
#define PIV_INS_SET_PIN_RETRIES     0xFA
#define PIV_INS_RESET               0xFB
#define PIV_INS_GET_VERSION         0xFD
#define PIV_INS_IMPORT_KEY          0xFE
#define PIV_INS_SET_MGMT_KEY        0xFF

// GET VERSION answer: the shared Yubico version. Hosts need major 5 to accept
// the card and read the serial.
#define PIV_VERSION_MAJOR SCARD_YK_VERSION_MAJOR
#define PIV_VERSION_MINOR SCARD_YK_VERSION_MINOR
#define PIV_VERSION_PATCH SCARD_YK_VERSION_PATCH
// The factory management key is AES-192 from version 5.7 on and 3DES below,
// with the same 24 bytes; tools derive the type from the version.
#define PIV_DEFAULT_MGMT_ALG \
    ((PIV_VERSION_MAJOR > 5 || PIV_VERSION_MINOR >= 7) ? PIV_ALG_AES192 : PIV_ALG_TDES)

// GET SERIAL answer length (big-endian serial number).
#define PIV_SERIAL_LEN 4

// --- Key references ---------------------------------------------------------
#define PIV_KEY_9A 0x9A  // PIV Authentication
#define PIV_KEY_9C 0x9C  // Digital Signature
#define PIV_KEY_9D 0x9D  // Key Management
#define PIV_KEY_9E 0x9E  // Card Authentication
#define PIV_KEY_9B 0x9B  // Management key
#define PIV_KEY_PIN 0x80 // Application PIN reference (VERIFY P2)
#define PIV_KEY_PUK 0x81 // PUK reference; blocked while the PIN is the badge PIN
#define PIV_KEY_F9 0xF9  // Attestation key: signs only the certificates of ATTEST
// Retired key management keys 82..95.
#define PIV_KEY_RETIRED_FIRST 0x82
#define PIV_RETIRED_KEYS      20
// Key slots in table order: 9A, 9C, 9D, 9E, then the retired slots. F9 has no
// place in the table.
#define PIV_STANDARD_KEYS 4
#define PIV_KEY_SLOTS (PIV_STANDARD_KEYS + PIV_RETIRED_KEYS)
// MOVE KEY: destination that deletes the key.
#define PIV_MOVE_DELETE 0xFF

// VERIFY: P1 00 verifies or queries, FF resets the security status. PIN and
// PUK fields are 8 bytes, padded with FF. The application PIN is either the
// badge PIN (ASCII digits, PinManager BADGE_PIN_MIN to the field length) or an
// own PIV PIN of 6 to 8 bytes with a PUK of the same form.
#define PIV_VERIFY_P1        0x00
#define PIV_VERIFY_P1_RESET  0xFF
#define PIV_PIN_FIELD_LEN    8
#define PIV_PIN_MIN_DIGITS   4
#define PIV_OWN_PIN_MIN      6
#define PIV_OWN_PIN_RETRIES  3  // attempts of PIN and PUK until SET PIN RETRIES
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
#define PIV_ALG_RSA3072  0x05
#define PIV_ALG_RSA1024  0x06
#define PIV_ALG_RSA2048  0x07
#define PIV_ALG_ECC_P256 0x11
#define PIV_ALG_ECC_P384 0x14
#define PIV_ALG_RSA4096  0x16
#define PIV_ALG_ED25519  0xE0
#define PIV_ALG_X25519   0xE1
#define PIV_ALG_TDES     0x03
#define PIV_ALG_AES128   0x08
#define PIV_ALG_AES192   0x0A
#define PIV_ALG_AES256   0x0C

// Management key 9B: 3DES (24-byte key, 8-byte block), AES-128, AES-192 or
// AES-256 (16-byte block). Factory default: 0102030405060708 three times.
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
#define PIV_TAG_RSA_MODULUS  0x81
#define PIV_TAG_RSA_EXPONENT 0x82
// IMPORT KEY: RSA values from 01 (p, q, dp, dq, qinv), then the other private keys.
#define PIV_TAG_RSA_P           0x01
#define PIV_RSA_PARTS           5
#define PIV_TAG_EC_PRIVATE      0x06
#define PIV_TAG_ED25519_PRIVATE 0x07
#define PIV_TAG_X25519_PRIVATE  0x08
// Longest result of a private key operation and longest public key, inner form
// of 7F49 (RSA-4096: 81 <modulus> 82 <exponent>).
#define PIV_KEY_RESULT_MAX   512
#define PIV_ECC_KEY_MAX      48  // longest scalar or seed
#define PIV_PUBLIC_KEY_MAX   521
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
#define PIV_SW_PIN_RETRIES      0x63C0  // low nibble = remaining retries, at most 15
#define PIV_SW_MEMORY_FAILURE   0x6581

// --- On-card PIV state (persisted by the backend) --------------------------
typedef struct {
    uint8_t version;                     // Layout version (1)
    uint8_t mgmt_alg;                    // PIV_ALG_TDES or PIV_ALG_AES* for key 9B
    uint8_t mgmt_is_default;             // 1 while the factory default key stands
    uint8_t mgmt_touch;                  // 1 when authentication with 9B needs a touch
    uint8_t mgmt_key[PIV_MGMT_KEY_MAX];  // pivMgmtKeyLen(mgmt_alg) bytes used
    uint8_t guid[16];                    // CHUID GUID (random, non-zero)
    uint8_t ccc_id[14];                  // CCC card identifier (random)
    uint8_t serial[PIV_SERIAL_LEN];      // GET SERIAL value (random, non-zero)
    // Policies and origin (PIV_ORIGIN_*) of the keys in the secure element,
    // indexed by pivKeyIndex(). Keys in the key store carry their own.
    uint8_t key_policy[PIV_KEY_SLOTS][PIV_POLICY_LEN];
    uint8_t key_origin[PIV_KEY_SLOTS];
} piv_state_t;

// What GET METADATA reports about a key besides its public part.
typedef struct {
    uint8_t alg;                     // PIV_ALG_*
    uint8_t policy[PIV_POLICY_LEN];  // DEFAULT stands for the slot default
    uint8_t origin;                  // PIV_ORIGIN_*
    bool software;                   // private key outside the ECC slots of the TROPIC01
} piv_key_info_t;

// One value of an IMPORT KEY command.
typedef struct {
    const uint8_t* data;
    size_t len;
} piv_bytes_t;

// State of the PIN or the PUK.
typedef struct {
    uint8_t total;      // attempts after a correct entry
    uint8_t remaining;  // 0: blocked
    bool is_default;    // factory value
} piv_pin_info_t;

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
    // Key operations. key_ref is a slot of the table or F9.
    //
    // False for a slot without a (readable) key.
    bool (*key_info)(uint8_t key_ref, piv_key_info_t* out);
    // True only for a slot that was read and holds no key; false after a read
    // error.
    bool (*key_absent)(uint8_t key_ref);
    // Public key in the inner form of 7F49: 86 <point or key>, or 81 <modulus>
    // 82 <exponent>. Returns the length, 0 without a key.
    size_t (*key_public)(uint8_t key_ref, uint8_t* out, size_t out_max);
    // Generates a key of algorithm alg with a PIN and touch policy (never
    // DEFAULT), replacing the key of the slot. Returns PIV_SW_OK, NO_SPACE,
    // CONDITIONS (no key store) or MEMORY_FAILURE.
    uint16_t (*key_generate)(uint8_t key_ref, uint8_t alg, const uint8_t policy[PIV_POLICY_LEN]);
    // Stores an imported key: PIV_RSA_PARTS parts for RSA, one for the others.
    // Returns the codes of key_generate or PIV_SW_DATA_INVALID for values that
    // are no key.
    uint16_t (*key_import)(uint8_t key_ref, uint8_t alg, const piv_bytes_t* parts,
                           const uint8_t policy[PIV_POLICY_LEN]);
    // Private operation; the result has at most PIV_KEY_RESULT_MAX bytes.
    // RSA: raw operation on a block of the modulus length. P-256 and P-384: DER
    // signature over a digest of the scalar length. Ed25519: signature over the
    // message. Returns the length, 0 on failure.
    size_t (*key_sign)(uint8_t key_ref, const uint8_t* in, size_t in_len, uint8_t* out);
    // Key agreement with a peer's uncompressed point or X25519 key. Returns the
    // length of the shared secret, 0 for a wrong peer and for keys that cannot:
    // keys in an ECC slot of the TROPIC01, RSA and Ed25519.
    size_t (*key_agree)(uint8_t key_ref, const uint8_t* peer, size_t peer_len, uint8_t* out);
    // Moves a key with its policies and origin to the empty slot dst. Returns
    // PIV_SW_CONDITIONS for a key in an ECC slot and for one that dst would
    // keep in an ECC slot.
    uint16_t (*key_move)(uint8_t dst, uint8_t src);
    // Returns PIV_SW_OK or MEMORY_FAILURE.
    uint16_t (*key_delete)(uint8_t key_ref);

    // True while PIV has its own PIN and PUK; false while the PIN is the badge PIN.
    bool (*own_pin)(void);
    // State of the PIN or PUK (PIV_KEY_PIN, PIV_KEY_PUK) in either mode.
    void (*pin_info)(uint8_t ref, piv_pin_info_t* out);
    // Changes with every wrong application PIN and every PIN change, on any
    // input path; a verified PIN is valid only while it stays the same.
    uint32_t (*pin_epoch)(void);
    // Badge PIN mode: verifies the badge PIN.
    bool (*pin_verify)(const char* pin);
    // Badge PIN mode: replaces the badge PIN; the current PIN counts like
    // pin_verify. Reports the change to the badge user
    // (cdc_core/feedback_report.h) unless it answers PIV_PIN_NEW_REJECTED.
    piv_pin_change_t (*pin_change)(const char* current_pin, const char* new_pin);
    // Own PIN mode: compares a PIN or PUK field; the attempt is stored first.
    bool (*own_verify)(uint8_t ref, const uint8_t field[PIV_PIN_FIELD_LEN]);
    // Own PIN mode: stores a new PIN or PUK with all attempts.
    bool (*own_set)(uint8_t ref, const uint8_t field[PIV_PIN_FIELD_LEN]);
    // Own PIN mode: factory PIN and PUK with these numbers of attempts.
    bool (*own_factory)(uint8_t pin_retries, uint8_t puk_retries);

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
    // than out_max or unreadable. object_store with len 0 deletes the object;
    // it returns PIV_SW_OK, NO_SPACE, CONDITIONS (no key store) or MEMORY_FAILURE.
    int  (*object_load)(uint32_t object_tag, uint8_t* out, size_t out_max);
    uint16_t (*object_store)(uint32_t object_tag, const uint8_t* data, size_t len);

    // RESET: erases every key and stored object except F9 and its certificate,
    // restores the default management key and draws new CHUID and CCC
    // identifiers; the serial and the PIN mode stay. An own PIN and PUK get
    // their factory values. Works with a missing or damaged state too.
    bool (*reset)(void);

    // Random bytes (strict TRNG on target).
    bool (*rng)(uint8_t* buf, size_t len);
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
