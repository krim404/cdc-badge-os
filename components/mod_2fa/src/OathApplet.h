/*
 * YKOATH applet: exposes the existing 2FA credential store (OathStore) over the
 * shared CCID interface so ykman / Yubico Authenticator can list and compute
 * codes. The credential store is the single source of truth; this applet holds
 * no secrets of its own beyond the CCID access key.
 *
 * The protocol state machine is free of secure-element / mbedtls / NVS
 * dependencies: every side effect goes through oath_backend_t, so the command
 * surface is host-testable with an in-memory fake.
 */

#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#include "cdc_scard/applet.h"

#ifdef __cplusplus
extern "C" {
#endif

// Field limits of the credential store (OathStore NAME_LEN / ISSUER_LEN /
// MAX_ENTRIES / MAX_HMAC_LEN). OATH_META_NAME_MAX is the YKOATH credential name
// limit, which bounds the account label and the full name alike.
enum {
    OATH_META_NAME_MAX = 64,
    OATH_META_ISSUER_MAX = 32,
    OATH_MAX_CREDENTIALS = 100,
    OATH_MAX_HMAC_LEN = 64,
};

// YKOATH credential metadata for one stored account.
typedef struct {
    bool used;
    char name[OATH_META_NAME_MAX + 1];      // account label
    char issuer[OATH_META_ISSUER_MAX + 1];  // issuer text, empty for none
    uint8_t type;       // 0 = TOTP, 1 = HOTP, 2 = CR
    uint8_t algorithm;  // 0 = SHA1, 1 = SHA256, 2 = SHA512
    uint8_t digits;
    uint32_t period;
    uint8_t flags;      // bit0 = touch required
} oath_meta_t;

// What a confirmation on the badge is for (oath_backend_t::confirm).
typedef enum {
    OATH_CONFIRM_CODE,       // CALCULATE of a touch-required credential
    OATH_CONFIRM_RESET,      // RESET of the application
    OATH_CONFIRM_RENAME,     // RENAME
    OATH_CONFIRM_DELETE,     // DELETE
    OATH_CONFIRM_REPLACE,    // PUT over a stored credential
    OATH_CONFIRM_FIRST_KEY,  // SET CODE while no access key is stored
} oath_confirm_t;

// Result of reading the access key.
typedef enum {
    OATH_AKEY_NONE,
    OATH_AKEY_SET,
    OATH_AKEY_UNREADABLE,  // Storage error: the applet stays closed
} oath_akey_t;

// Result of storing a credential.
typedef enum {
    OATH_PUT_OK,
    OATH_PUT_NO_SPACE,  // Every slot is taken
    OATH_PUT_FAILED,    // Storage error
} oath_put_t;

// Store + crypto backend. All pointers must be set before registration.
typedef struct {
    // Enumeration (no secrets).
    uint16_t (*capacity)(void);
    bool (*read)(uint16_t slot, oath_meta_t* out);

    // CALCULATE backend: HMAC for an 8-byte challenge (TOTP) or the next
    // counter value (HOTP), before truncation.
    bool (*calculate)(uint16_t slot, const uint8_t challenge[8],
                      uint8_t hmac[OATH_MAX_HMAC_LEN], size_t* hmacLen, uint8_t* digits);

    // True when the store takes a credential with these parameters.
    bool (*valid)(uint8_t type, const char* name, const char* issuer, uint8_t digits,
                  uint32_t period, uint8_t algorithm);

    // Mutations. put replaces the TOTP/HOTP credential with the same issuer
    // and label in place, otherwise adds one. Challenge-response entries are
    // never touched.
    oath_put_t (*put)(uint8_t type, const char* name, const char* issuer,
                      const uint8_t* key, uint8_t keyLen, uint8_t digits,
                      uint32_t period, uint8_t algorithm, uint64_t counter, uint8_t flags);
    bool (*rename)(uint16_t slot, const char* name, const char* issuer, uint32_t period);
    bool (*remove)(uint16_t slot);
    // RESET: every TOTP/HOTP credential and the device salt; CR entries stay.
    // False when a credential was not erased; the salt then stays.
    bool (*wipeAll)(void);

    // Access key (CCID password).
    void (*devId)(uint8_t out[8]);
    oath_akey_t (*akeyGet)(uint8_t out[16]);
    bool (*akeySet)(const uint8_t key[16]);
    void (*akeyClear)(void);

    // HMAC-SHA1 for access-key challenge/response.
    bool (*hmacSha1)(const uint8_t* key, size_t keyLen,
                     const uint8_t* data, size_t dataLen, uint8_t out[20]);
    bool (*rng)(uint8_t* buf, size_t len);

    // Asks the user to confirm on the badge and waits for the answer. name is
    // the full YKOATH name of the credential, NULL for RESET and SET CODE;
    // new_name is that of a RENAME, NULL otherwise. False when declined or not answered in time.
    bool (*confirm)(oath_confirm_t reason, const char* name, const char* new_name);
} oath_backend_t;

void oath_set_backend(const oath_backend_t* backend);
const scard_applet_t* oath_applet(void);

#ifdef __cplusplus
}
#endif
