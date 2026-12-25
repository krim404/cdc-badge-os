/*
 * PIV applet APDU state machine (NIST SP 800-73-4).
 *
 * Hardware- and crypto-free: every side effect but the feedback to the badge
 * user (cdc_core/feedback_report.h) goes through piv_backend_t so the whole
 * command surface is host-testable. Response chaining, command
 * chaining and PIN/management session gating are handled here; key material,
 * the management-key cipher, ECDSA, ECDH, PIN checks, touch confirmation and
 * persistence live behind the backend.
 */

#include "piv_defs.h"
#include "piv_tlv.h"
#include "piv_objects.h"

#include "cdc_core/feedback_report.h"
#include "cdc_log.h"
#include "cdc_scard/apdu.h"
#include "cdc_scard/resp_chain.h"
#include <mbedtls/platform_util.h>

#include <string.h>

#if defined(__has_include)
#  if __has_include(<esp_attr.h>)
#    include <esp_attr.h>
#  endif
#endif
#ifndef EXT_RAM_BSS_ATTR
#  define EXT_RAM_BSS_ATTR
#endif

namespace cdc::mod_piv {
namespace {

const char* const TAG = "PIV";

const piv_backend_t* g_backend = nullptr;

// --- Session state (wiped on SELECT, deselect and card reset) --------------
bool g_pin_verified = false;
// PIN-always: set by a successful VERIFY, consumed by the next command.
bool g_pin_just_verified = false;
// True while the command right after that VERIFY runs.
bool g_pin_always_ok = false;
// pin_epoch() of the backend when the PIN state was last checked.
uint32_t g_pin_epoch_seen = 0;
bool g_mgmt_authenticated = false;
bool g_witness_valid = false;
uint8_t g_witness[PIV_MGMT_BLOCK_MAX];

// Command-chaining accumulator (largest input is a PUT DATA of one object).
EXT_RAM_BSS_ATTR uint8_t g_chain[PIV_OBJECT_IO_MAX];
size_t g_chain_len = 0;
bool g_chain_open = false;
uint8_t g_chain_ins = 0, g_chain_p1 = 0, g_chain_p2 = 0;

// Response under construction; while chained, its unsent rest for GET RESPONSE.
EXT_RAM_BSS_ATTR uint8_t g_build[PIV_OBJECT_IO_MAX];
resp_chain_t g_out = {g_build, 0, 0};

void resetChain() {
    mbedtls_platform_zeroize(g_chain, g_chain_len);
    g_chain_len = 0;
    g_chain_open = false;
    g_chain_ins = g_chain_p1 = g_chain_p2 = 0;
}

// Appends the data field of a chain block. False when the chain overflows.
bool appendChain(const apdu_t* a) {
    if (g_chain_len + a->lc > sizeof(g_chain)) return false;
    if (a->lc > 0) memcpy(g_chain + g_chain_len, a->data, a->lc);
    g_chain_len += a->lc;
    return true;
}

int sw(uint8_t* resp, uint16_t s) {
    resp[0] = static_cast<uint8_t>(s >> 8);
    resp[1] = static_cast<uint8_t>(s);
    return 2;
}

// Sends g_build[0, len) with response chaining (cdc_scard/resp_chain.h).
int emit(size_t len, uint32_t le, uint8_t* resp, size_t resp_max) {
    return resp_chain_emit(&g_out, len, le, resp, resp_max);
}

// --- Feedback to the badge user (cdc_core/feedback_report.h) ---------------
constexpr uint16_t kSw1Mask = 0xFF00;
constexpr uint16_t kSwRetriesMask = 0x000F;  // low nibble of 63Cx

uint16_t statusWord(const uint8_t* resp, int len) {
    return static_cast<uint16_t>((resp[len - 2] << 8) | resp[len - 1]);
}

// 9000, or the 61xx of a response sent in parts.
bool succeeded(uint16_t s) {
    return s == PIV_SW_OK || (s & kSw1Mask) == PIV_SW_MORE_DATA;
}

// Reports op with the outcome of the response resp[0, len); returns len.
int reported(feedback_op_t op, int len, const uint8_t* resp) {
    feedback_report(FEEDBACK_SVC_PIV, op, succeeded(statusWord(resp, len)) ? FEEDBACK_OK : FEEDBACK_FAILED);
    return len;
}

// Reports a PIN check from its status word: 63Cx wrong with x retries left,
// 6983 blocked.
void reportPinCheck(const uint8_t* resp, int len) {
    const uint16_t s = statusWord(resp, len);
    if (s == PIV_SW_AUTH_BLOCKED) {
        feedback_report_verify(FEEDBACK_SVC_PIV, false, 0);
    } else if ((s & ~kSwRetriesMask) == PIV_SW_PIN_RETRIES) {
        feedback_report_verify(FEEDBACK_SVC_PIV, false, s & kSwRetriesMask);
    } else {
        feedback_report_verify(FEEDBACK_SVC_PIV, s == PIV_SW_OK, FEEDBACK_REMAINING_UNKNOWN);
    }
}

// --- SELECT ----------------------------------------------------------------
int cmdSelect(const apdu_t* a, const uint8_t* data, size_t lc,
              uint8_t* resp, size_t resp_max) {
    if (a->p1 != PIV_SELECT_BY_DF_NAME || a->p2 != PIV_SELECT_FIRST)
        return sw(resp, PIV_SW_INCORRECT_P1P2);
    if (apdu_aid_match(kPivAid, sizeof(kPivAid), data, lc) == 0)
        return sw(resp, PIV_SW_FILE_NOT_FOUND);
    g_pin_verified = false;
    g_pin_just_verified = false;
    g_mgmt_authenticated = false;
    g_witness_valid = false;
    size_t n = buildApt(g_build, sizeof(g_build));
    if (n == 0) return sw(resp, PIV_SW_DATA_INVALID);
    return emit(n, a->le, resp, resp_max);
}

// --- GET DATA --------------------------------------------------------------
// Reads the object tag from the 5C tag list. False when malformed.
bool parseObjectTag(const uint8_t* data, size_t lc, uint32_t* obj) {
    const uint8_t* tagVal = nullptr;
    size_t tagLen = 0;
    if (!tlvFind(data, lc, PIV_TAG_TAG_LIST, &tagVal, &tagLen) || tagLen == 0 || tagLen > 3)
        return false;
    *obj = 0;
    for (size_t i = 0; i < tagLen; i++) *obj = (*obj << 8) | tagVal[i];
    return true;
}

// Loads a stored object into g_build as 53 <len> <value>. Returns the length,
// 0 when the object is absent.
size_t loadStoredObject(uint32_t obj) {
    // Room for the largest 53 header (tag + 3 length bytes) in front of the value.
    constexpr size_t kHeaderMax = 4;
    int n = g_backend->object_load(obj, g_build + kHeaderMax, PIV_OBJECT_MAX);
    if (n <= 0) return 0;
    uint8_t header[kHeaderMax];
    size_t hl = tlvWriteTag(header, sizeof(header), PIV_TAG_DATA_OBJECT);
    hl += tlvWriteLen(header + hl, sizeof(header) - hl, static_cast<size_t>(n));
    memmove(g_build + hl, g_build + kHeaderMax, static_cast<size_t>(n));
    memcpy(g_build, header, hl);
    return hl + static_cast<size_t>(n);
}

int cmdGetData(const uint8_t* data, size_t lc, uint8_t* resp, size_t resp_max, uint32_t le) {
    uint32_t obj = 0;
    if (!parseObjectTag(data, lc, &obj)) return sw(resp, PIV_SW_DATA_INVALID);

    size_t n = 0;
    switch (pivObjectKind(obj, g_backend->retired_keys)) {
        case PIV_OBJECT_GENERATED:
            n = buildDiscovery(g_build, sizeof(g_build));
            break;
        case PIV_OBJECT_STORED_OR_BUILT: {
            n = loadStoredObject(obj);
            if (n > 0) break;
            piv_state_t st;
            if (!g_backend->state_load(&st)) return sw(resp, PIV_SW_FILE_NOT_FOUND);
            // Body inside tag 0x53, built behind room for its header.
            constexpr size_t kBodyOffset = 4;
            uint8_t* body = g_build + kBodyOffset;
            const size_t cap = sizeof(g_build) - kBodyOffset;
            size_t bodyLen = (obj == PIV_OBJ_CHUID) ? buildChuid(st.guid, body, cap)
                                                    : buildCcc(st.ccc_id, body, cap);
            if (bodyLen == 0) return sw(resp, PIV_SW_FILE_NOT_FOUND);
            uint8_t header[kBodyOffset];
            size_t hl = tlvWriteTag(header, sizeof(header), PIV_TAG_DATA_OBJECT);
            hl += tlvWriteLen(header + hl, sizeof(header) - hl, bodyLen);
            memmove(g_build + hl, body, bodyLen);
            memcpy(g_build, header, hl);
            n = hl + bodyLen;
            break;
        }
        case PIV_OBJECT_STORED_PIN_READ:
            if (!g_pin_verified) return sw(resp, PIV_SW_SECURITY_STATUS);
            n = loadStoredObject(obj);
            break;
        case PIV_OBJECT_STORED:
            n = loadStoredObject(obj);
            break;
        case PIV_OBJECT_UNKNOWN:
            break;
    }
    if (n == 0) return sw(resp, PIV_SW_FILE_NOT_FOUND);
    return emit(n, le, resp, resp_max);
}

// --- VERIFY ----------------------------------------------------------------
int retriesStatus(uint8_t* resp) {
    if (g_backend->pin_blocked()) return sw(resp, PIV_SW_AUTH_BLOCKED);
    return sw(resp, static_cast<uint16_t>(PIV_SW_PIN_RETRIES | (g_backend->pin_retries() & kSwRetriesMask)));
}

// Reads an 8-byte PIN field (digits, then only FF padding) into pin as a C
// string. False when the field holds fewer than PIV_PIN_MIN_DIGITS digits or
// anything else.
bool parsePinField(const uint8_t* field, char pin[PIV_PIN_FIELD_LEN + 1]) {
    size_t n = 0;
    while (n < PIV_PIN_FIELD_LEN && field[n] >= '0' && field[n] <= '9') {
        pin[n] = static_cast<char>(field[n]);
        n++;
    }
    pin[n] = '\0';
    bool wellFormed = n >= PIV_PIN_MIN_DIGITS;
    for (size_t i = n; i < PIV_PIN_FIELD_LEN; i++) wellFormed = wellFormed && field[i] == PIV_PIN_PAD;
    return wellFormed;
}

bool isEmptyPinField(const uint8_t* field) {
    for (size_t i = 0; i < PIV_PIN_FIELD_LEN; i++) {
        if (field[i] != PIV_PIN_PAD) return false;
    }
    return true;
}

int cmdVerify(const apdu_t* a, const uint8_t* data, size_t lc, uint8_t* resp) {
    if (a->p2 != PIV_KEY_PIN) return sw(resp, PIV_SW_REF_NOT_FOUND);

    if (a->p1 == PIV_VERIFY_P1_RESET) {
        if (lc != 0) return sw(resp, PIV_SW_WRONG_LENGTH);
        g_pin_verified = false;
        return sw(resp, PIV_SW_OK);
    }
    if (a->p1 != PIV_VERIFY_P1) return sw(resp, PIV_SW_INCORRECT_P1P2);
    if (lc == 0) {  // retry-counter query
        if (g_pin_verified) return sw(resp, PIV_SW_OK);
        return retriesStatus(resp);
    }
    if (lc != PIV_PIN_FIELD_LEN) return sw(resp, PIV_SW_WRONG_LENGTH);

    // An empty PIN (padding only) is a wrong PIN, as on a YubiKey: ykman piv
    // reset uses up the PIN attempts this way.
    char pin[PIV_PIN_FIELD_LEN + 1];
    if (!parsePinField(data, pin) && !isEmptyPinField(data)) {
        mbedtls_platform_zeroize(pin, sizeof(pin));
        return sw(resp, PIV_SW_DATA_INVALID);
    }
    if (g_backend->pin_blocked()) {
        mbedtls_platform_zeroize(pin, sizeof(pin));
        return sw(resp, PIV_SW_AUTH_BLOCKED);
    }

    bool verified = g_backend->pin_verify(pin);
    mbedtls_platform_zeroize(pin, sizeof(pin));
    g_pin_verified = verified;
    g_pin_just_verified = verified;
    if (verified) return sw(resp, PIV_SW_OK);
    return retriesStatus(resp);
}

// --- CHANGE REFERENCE DATA -------------------------------------------------
// PIN (P2 80): current PIN field, then new PIN field, both in the VERIFY
// format. The application PIN is the badge PIN, so this changes the badge PIN.
// A new PIN of a format the badge does not allow answers 6985 without consuming a retry.
// The card has no PUK: P2 81 answers 6983 (blocked). A change pin_change
// decides is reported by the backend, every other one here.
int cmdChangeReference(const apdu_t* a, const uint8_t* data, size_t lc, uint8_t* resp) {
    if (a->p1 != PIV_CHANGE_REF_P1) return sw(resp, PIV_SW_INCORRECT_P1P2);
    if (a->p2 == PIV_KEY_PUK) return reported(FEEDBACK_OP_CHANGE_PIN, sw(resp, PIV_SW_AUTH_BLOCKED), resp);
    if (a->p2 != PIV_KEY_PIN) return sw(resp, PIV_SW_REF_NOT_FOUND);
    if (lc != 2 * PIV_PIN_FIELD_LEN) return sw(resp, PIV_SW_WRONG_LENGTH);

    char current[PIV_PIN_FIELD_LEN + 1];
    char next[PIV_PIN_FIELD_LEN + 1];
    const bool currentOk = parsePinField(data, current);
    const bool nextOk = parsePinField(data + PIV_PIN_FIELD_LEN, next);
    uint16_t status = PIV_SW_OK;
    bool wrongPin = false;
    bool backendReported = false;
    if (!currentOk) {
        status = PIV_SW_DATA_INVALID;
    } else if (!nextOk) {
        status = PIV_SW_CONDITIONS;
    } else if (g_backend->pin_blocked()) {
        status = PIV_SW_AUTH_BLOCKED;
    } else {
        const piv_pin_change_t change = g_backend->pin_change(current, next);
        backendReported = change != PIV_PIN_NEW_REJECTED;
        switch (change) {
            case PIV_PIN_CHANGED: break;
            case PIV_PIN_WRONG: wrongPin = true; break;
            case PIV_PIN_NEW_REJECTED: status = PIV_SW_CONDITIONS; break;
            case PIV_PIN_CHANGE_FAILED: status = PIV_SW_SECURITY_STATUS; break;
        }
    }
    mbedtls_platform_zeroize(current, sizeof(current));
    mbedtls_platform_zeroize(next, sizeof(next));
    if (!backendReported) feedback_report(FEEDBACK_SVC_PIV, FEEDBACK_OP_CHANGE_PIN, FEEDBACK_FAILED);
    if (!wrongPin) return sw(resp, status);
    // As a wrong VERIFY.
    g_pin_verified = false;
    return retriesStatus(resp);
}

// --- GENERAL AUTHENTICATE --------------------------------------------------
// Stored PIN policy of a key, the slot default while none is stored.
uint8_t pinPolicyOf(const piv_state_t& st, uint8_t keyRef, int idx) {
    uint8_t p = st.key_policy[idx][PIV_POLICY_PIN];
    return p == PIV_PIN_POLICY_DEFAULT ? pivDefaultPinPolicy(keyRef) : p;
}

bool pinPolicyMet(uint8_t pinPolicy) {
    switch (pinPolicy) {
        case PIV_PIN_POLICY_NEVER: return true;
        case PIV_PIN_POLICY_ALWAYS: return g_pin_always_ok;
        default: return g_pin_verified;
    }
}

// Stored touch policy of a key, never while none is stored.
uint8_t touchPolicyOf(const piv_state_t& st, int idx) {
    const uint8_t t = st.key_policy[idx][PIV_POLICY_TOUCH];
    return t == PIV_TOUCH_POLICY_DEFAULT ? static_cast<uint8_t>(PIV_TOUCH_POLICY_NEVER) : t;
}

// How often a touch policy asks: never < cached < always.
int touchRank(uint8_t touchPolicy) {
    switch (touchPolicy) {
        case PIV_TOUCH_POLICY_NEVER: return 0;
        case PIV_TOUCH_POLICY_CACHED: return 1;
        case PIV_TOUCH_POLICY_ALWAYS: return 2;
        default: return -1;
    }
}

bool touchPolicyMet(uint8_t touchPolicy, uint8_t keyRef) {
    if (touchPolicy == PIV_TOUCH_POLICY_NEVER) return true;
    return g_backend->touch_confirm(PIV_TOUCH_KEY, keyRef, touchPolicy == PIV_TOUCH_POLICY_CACHED);
}

// Yubico mutual authentication with the management key. Step 1: the host
// sends an empty witness (80 00) and gets the encrypted witness. Step 2: it
// returns the decrypted witness with its own challenge (81) and gets the
// encrypted challenge (82). P1 names the algorithm and must match the key.
int mgmtAuth(uint8_t alg, const uint8_t* inner, size_t innerLen,
             uint8_t* resp, size_t resp_max, uint32_t le) {
    piv_state_t st;
    if (!g_backend->state_load(&st)) return sw(resp, PIV_SW_SECURITY_STATUS);
    if (alg != st.mgmt_alg) return sw(resp, PIV_SW_DATA_INVALID);
    const size_t block = pivMgmtBlockLen(alg);

    const uint8_t* wit = nullptr; size_t witLen = 0;
    const uint8_t* chal = nullptr; size_t chalLen = 0;
    bool hasWit = tlvFind(inner, innerLen, PIV_TAG_WITNESS, &wit, &witLen);
    bool hasChal = tlvFind(inner, innerLen, PIV_TAG_CHALLENGE, &chal, &chalLen);

    uint32_t tag = 0;
    uint8_t enc[PIV_MGMT_BLOCK_MAX];
    if (hasWit && witLen == 0 && !hasChal) {
        if (!g_backend->rng(g_witness, block)) return sw(resp, PIV_SW_SECURITY_STATUS);
        if (!g_backend->mgmt_encrypt(g_witness, enc)) return sw(resp, PIV_SW_SECURITY_STATUS);
        g_witness_valid = true;
        tag = PIV_TAG_WITNESS;
    } else if (hasWit && witLen == block && hasChal && chalLen == block) {
        const bool match = g_witness_valid && memcmp(wit, g_witness, block) == 0;
        g_witness_valid = false;
        if (!match) {
            feedback_report_verify(FEEDBACK_SVC_PIV, false, FEEDBACK_REMAINING_UNKNOWN);
            return sw(resp, PIV_SW_SECURITY_STATUS);
        }
        if (st.mgmt_touch && !g_backend->touch_confirm(PIV_TOUCH_MGMT, PIV_KEY_9B, false))
            return sw(resp, PIV_SW_SECURITY_STATUS);
        if (!g_backend->mgmt_encrypt(chal, enc)) return sw(resp, PIV_SW_SECURITY_STATUS);
        g_mgmt_authenticated = true;
        feedback_report_verify(FEEDBACK_SVC_PIV, true, FEEDBACK_REMAINING_UNKNOWN);
        tag = PIV_TAG_RESPONSE;
    } else {
        return sw(resp, PIV_SW_DATA_INVALID);
    }
    uint8_t tmpl[PIV_MGMT_BLOCK_MAX + 2];
    size_t p = 0;
    size_t op = 0;
    if (!tlvWrite(tmpl, sizeof(tmpl), &p, tag, enc, block) ||
        !tlvWrite(g_build, sizeof(g_build), &op, PIV_TAG_DYN_AUTH, tmpl, p))
        return sw(resp, PIV_SW_SECURITY_STATUS);
    return emit(op, le, resp, resp_max);
}

// Feedback operation of GENERAL AUTHENTICATE with a key: key agreement
// (tag 85) decrypts; a signature authenticates with 9A and 9E, else signs.
feedback_op_t keyAuthOp(uint8_t keyRef, const uint8_t* inner, size_t innerLen) {
    const uint8_t* point = nullptr; size_t pointLen = 0;
    if (tlvFind(inner, innerLen, PIV_TAG_EXP, &point, &pointLen)) return FEEDBACK_OP_DECRYPT;
    return (keyRef == PIV_KEY_9A || keyRef == PIV_KEY_9E) ? FEEDBACK_OP_AUTHENTICATE : FEEDBACK_OP_SIGN;
}

// Logs why GENERAL AUTHENTICATE with a key was refused and returns 6982.
int keyAuthRefused(uint8_t keyRef, const char* reason, uint8_t* resp) {
    LOG_W(TAG, "GENERAL AUTHENTICATE %02X refused: %s", keyRef, reason);
    return sw(resp, PIV_SW_SECURITY_STATUS);
}

// GENERAL AUTHENTICATE with a key: signature or ECDH.
int keyAuth(uint8_t alg, uint8_t keyRef, const uint8_t* inner, size_t innerLen,
            uint8_t* resp, size_t resp_max, uint32_t le) {
    const int idx = pivKeyIndex(keyRef, g_backend->retired_keys);
    if (idx < 0) return sw(resp, PIV_SW_WRONG_P1P2);
    if (alg != PIV_ALG_ECC_P256) return sw(resp, PIV_SW_DATA_INVALID);

    // ECDH: peer public point in tag 0x85. Otherwise a signature over the
    // digest in tag 0x81.
    const uint8_t* point = nullptr; size_t pointLen = 0;
    const uint8_t* chal = nullptr; size_t chalLen = 0;
    const bool ecdh = tlvFind(inner, innerLen, PIV_TAG_EXP, &point, &pointLen);
    if (!ecdh && (!tlvFind(inner, innerLen, PIV_TAG_CHALLENGE, &chal, &chalLen) || chalLen == 0))
        return sw(resp, PIV_SW_DATA_INVALID);

    if (!g_backend->key_present(keyRef)) return sw(resp, PIV_SW_REF_NOT_FOUND);
    piv_state_t st;
    if (!g_backend->state_load(&st)) return keyAuthRefused(keyRef, "state not loaded", resp);
    const uint8_t pinPolicy = pinPolicyOf(st, keyRef, idx);
    if (!pinPolicyMet(pinPolicy)) return keyAuthRefused(keyRef, "PIN policy not met", resp);
    if (!touchPolicyMet(touchPolicyOf(st, idx), keyRef)) return keyAuthRefused(keyRef, "touch not confirmed", resp);

    if (ecdh) {
        if (pointLen != 65 || point[0] != 0x04) return sw(resp, PIV_SW_DATA_INVALID);
        uint8_t shared[32];
        if (!g_backend->key_ecdh(keyRef, point, shared)) return sw(resp, PIV_SW_DATA_INVALID);
        uint8_t tmpl[40];
        size_t p = 0;
        size_t op = 0;
        bool ok = tlvWrite(tmpl, sizeof(tmpl), &p, PIV_TAG_RESPONSE, shared, sizeof(shared)) &&
                  tlvWrite(g_build, sizeof(g_build), &op, PIV_TAG_DYN_AUTH, tmpl, p);
        mbedtls_platform_zeroize(shared, sizeof(shared));
        mbedtls_platform_zeroize(tmpl, sizeof(tmpl));
        if (!ok) return sw(resp, PIV_SW_SECURITY_STATUS);
        return emit(op, le, resp, resp_max);
    }

    // Normalize the host digest to 32 bytes (leftmost bytes, left-zero-padded).
    uint8_t digest[32] = {0};
    if (chalLen >= 32) {
        memcpy(digest, chal, 32);
    } else {
        memcpy(digest + (32 - chalLen), chal, chalLen);
    }
    uint8_t rs[64];
    if (!g_backend->key_sign(keyRef, digest, rs)) return keyAuthRefused(keyRef, "sign failed", resp);

    uint8_t der[80];
    size_t derLen = derEncodeEcdsaSig(rs, der, sizeof(der));
    if (derLen == 0) return keyAuthRefused(keyRef, "signature encoding failed", resp);
    uint8_t tmpl[96];
    size_t p = 0;
    if (!tlvWrite(tmpl, sizeof(tmpl), &p, PIV_TAG_RESPONSE, der, derLen))
        return sw(resp, PIV_SW_SECURITY_STATUS);
    size_t op = 0;
    if (!tlvWrite(g_build, sizeof(g_build), &op, PIV_TAG_DYN_AUTH, tmpl, p))
        return sw(resp, PIV_SW_SECURITY_STATUS);
    return emit(op, le, resp, resp_max);
}

int cmdGeneralAuth(const apdu_t* a, const uint8_t* data, size_t lc,
                   uint8_t* resp, size_t resp_max, uint32_t le) {
    uint8_t alg = a->p1;
    uint8_t keyRef = a->p2;

    const uint8_t* inner = nullptr; size_t innerLen = 0;
    if (!tlvFind(data, lc, PIV_TAG_DYN_AUTH, &inner, &innerLen))
        return sw(resp, PIV_SW_DATA_INVALID);

    if (keyRef == PIV_KEY_9B) {
        return mgmtAuth(alg, inner, innerLen, resp, resp_max, le);
    }
    return reported(keyAuthOp(keyRef, inner, innerLen),
                    keyAuth(alg, keyRef, inner, innerLen, resp, resp_max, le), resp);
}

// --- GENERATE ASYMMETRIC KEY PAIR ------------------------------------------
// Reads the optional AA (PIN policy) and AB (touch policy) of a key template
// and resolves "default" to the slot default. False when a value is invalid.
bool parsePolicies(const uint8_t* tmpl, size_t tmplLen, uint8_t keyRef,
                   uint8_t* pinPolicy, uint8_t* touchPolicy) {
    *pinPolicy = PIV_PIN_POLICY_DEFAULT;
    *touchPolicy = PIV_TOUCH_POLICY_DEFAULT;
    const uint8_t* v = nullptr; size_t vLen = 0;
    if (tlvFind(tmpl, tmplLen, PIV_TAG_PIN_POLICY, &v, &vLen)) {
        if (vLen != 1 || v[0] > PIV_PIN_POLICY_ALWAYS) return false;
        *pinPolicy = v[0];
    }
    if (tlvFind(tmpl, tmplLen, PIV_TAG_TOUCH_POLICY, &v, &vLen)) {
        if (vLen != 1 || v[0] > PIV_TOUCH_POLICY_CACHED) return false;
        *touchPolicy = v[0];
    }
    if (*pinPolicy == PIV_PIN_POLICY_DEFAULT) *pinPolicy = pivDefaultPinPolicy(keyRef);
    if (*touchPolicy == PIV_TOUCH_POLICY_DEFAULT) *touchPolicy = PIV_TOUCH_POLICY_NEVER;
    return true;
}

// Generates the key of a checked GENERATE and answers its public key.
int runGenerate(uint8_t keyRef, uint8_t pinPolicy, uint8_t touchPolicy,
                uint8_t* resp, size_t resp_max, uint32_t le) {
    uint8_t pub[65];
    if (!g_backend->key_generate(keyRef, pinPolicy, touchPolicy, pub))
        return sw(resp, PIV_SW_SECURITY_STATUS);

    uint8_t inner[80];
    size_t ip = 0;
    if (!tlvWrite(inner, sizeof(inner), &ip, PIV_TAG_PUBKEY_POINT, pub, 65))
        return sw(resp, PIV_SW_SECURITY_STATUS);
    size_t op = 0;
    if (!tlvWrite(g_build, sizeof(g_build), &op, PIV_TAG_PUBKEY, inner, ip))
        return sw(resp, PIV_SW_SECURITY_STATUS);
    return emit(op, le, resp, resp_max);
}

// Only a GENERATE that passed every check reports its outcome; a refused or
// malformed one reports nothing.
int cmdGenerate(const apdu_t* a, const uint8_t* data, size_t lc,
                uint8_t* resp, size_t resp_max, uint32_t le) {
    if (a->p1 != 0x00) return sw(resp, PIV_SW_INCORRECT_P1P2);
    if (!g_mgmt_authenticated) return sw(resp, PIV_SW_SECURITY_STATUS);
    uint8_t keyRef = a->p2;
    if (pivKeyIndex(keyRef, g_backend->retired_keys) < 0) return sw(resp, PIV_SW_WRONG_P1P2);

    // AC { 80 <alg> [AA <PIN policy>] [AB <touch policy>] }
    const uint8_t* tmpl = nullptr; size_t tmplLen = 0;
    if (!tlvFind(data, lc, PIV_TAG_ALG_ID, &tmpl, &tmplLen))
        return sw(resp, PIV_SW_DATA_INVALID);
    const uint8_t* algId = nullptr; size_t algIdLen = 0;
    if (!tlvFind(tmpl, tmplLen, 0x80, &algId, &algIdLen) || algIdLen != 1 ||
        algId[0] != PIV_ALG_ECC_P256)
        return sw(resp, PIV_SW_DATA_INVALID);
    uint8_t pinPolicy = 0;
    uint8_t touchPolicy = 0;
    if (!parsePolicies(tmpl, tmplLen, keyRef, &pinPolicy, &touchPolicy))
        return sw(resp, PIV_SW_DATA_INVALID);
    return reported(FEEDBACK_OP_KEY_CREATE,
                    runGenerate(keyRef, pinPolicy, touchPolicy, resp, resp_max, le), resp);
}

// --- PUT DATA --------------------------------------------------------------
// 5C <tag> 53 <value>; an empty value deletes the object.
int cmdPutData(const uint8_t* data, size_t lc, uint8_t* resp) {
    if (!g_mgmt_authenticated) return sw(resp, PIV_SW_SECURITY_STATUS);
    uint32_t obj = 0;
    if (!parseObjectTag(data, lc, &obj)) return sw(resp, PIV_SW_DATA_INVALID);
    const PivObjectKind kind = pivObjectKind(obj, g_backend->retired_keys);
    if (kind == PIV_OBJECT_UNKNOWN || kind == PIV_OBJECT_GENERATED)
        return sw(resp, PIV_SW_DATA_INVALID);

    const uint8_t* body = nullptr; size_t bodyLen = 0;
    if (!tlvFind(data, lc, PIV_TAG_DATA_OBJECT, &body, &bodyLen))
        return sw(resp, PIV_SW_DATA_INVALID);
    if (bodyLen > PIV_OBJECT_MAX) return sw(resp, PIV_SW_NO_SPACE);
    if (!g_backend->object_store(obj, body, bodyLen)) return sw(resp, PIV_SW_SECURITY_STATUS);
    return sw(resp, PIV_SW_OK);
}

// --- Yubico GET METADATA (INS F7) ------------------------------------------
int cmdGetMetadata(const apdu_t* a, uint8_t* resp, size_t resp_max, uint32_t le) {
    piv_state_t st;
    if (!g_backend->state_load(&st)) return sw(resp, PIV_SW_FILE_NOT_FOUND);
    const uint8_t keyRef = a->p2;
    size_t p = 0;
    bool ok = true;

    if (keyRef == PIV_KEY_9B) {
        // Management key: algorithm, policy (no PIN policy, touch), default flag.
        const uint8_t policy[PIV_POLICY_LEN] = {
            PIV_PIN_POLICY_DEFAULT,
            st.mgmt_touch ? static_cast<uint8_t>(PIV_TOUCH_POLICY_ALWAYS)
                          : static_cast<uint8_t>(PIV_TOUCH_POLICY_NEVER)};
        ok = tlvWrite(g_build, sizeof(g_build), &p, PIV_META_ALGORITHM, &st.mgmt_alg, 1) &&
             tlvWrite(g_build, sizeof(g_build), &p, PIV_META_POLICY, policy, sizeof(policy)) &&
             tlvWrite(g_build, sizeof(g_build), &p, PIV_META_IS_DEFAULT, &st.mgmt_is_default, 1);
    } else if (keyRef == PIV_KEY_PIN || keyRef == PIV_KEY_PUK) {
        // Application PIN = badge PIN: never a factory default; retries total,
        // remaining. The card has no PUK and reports it as blocked.
        const uint8_t isDefault = 0;
        const uint8_t retries[2] = {
            g_backend->pin_retries_max(),
            keyRef == PIV_KEY_PIN ? g_backend->pin_retries() : static_cast<uint8_t>(0)};
        ok = tlvWrite(g_build, sizeof(g_build), &p, PIV_META_IS_DEFAULT, &isDefault, 1) &&
             tlvWrite(g_build, sizeof(g_build), &p, PIV_META_RETRIES, retries, sizeof(retries));
    } else {
        // Key slots: empty slots and slots this card does not have answer 6A88.
        const int idx = pivKeyIndex(keyRef, g_backend->retired_keys);
        if (idx < 0 || !g_backend->key_present(keyRef)) return sw(resp, PIV_SW_REF_NOT_FOUND);
        uint8_t pub[65];
        if (!g_backend->key_pubkey(keyRef, pub)) return sw(resp, PIV_SW_REF_NOT_FOUND);
        const uint8_t alg = PIV_ALG_ECC_P256;
        const uint8_t policy[PIV_POLICY_LEN] = {pinPolicyOf(st, keyRef, idx), touchPolicyOf(st, idx)};
        const uint8_t origin = st.key_origin[idx] == PIV_ORIGIN_IMPORTED
                                   ? static_cast<uint8_t>(PIV_ORIGIN_IMPORTED)
                                   : static_cast<uint8_t>(PIV_ORIGIN_GENERATED);
        // Public key as 04 { 86 <uncompressed point> }.
        uint8_t point[80];
        size_t pp = 0;
        ok = tlvWrite(point, sizeof(point), &pp, PIV_TAG_PUBKEY_POINT, pub, sizeof(pub)) &&
             tlvWrite(g_build, sizeof(g_build), &p, PIV_META_ALGORITHM, &alg, 1) &&
             tlvWrite(g_build, sizeof(g_build), &p, PIV_META_POLICY, policy, sizeof(policy)) &&
             tlvWrite(g_build, sizeof(g_build), &p, PIV_META_ORIGIN, &origin, 1) &&
             tlvWrite(g_build, sizeof(g_build), &p, PIV_META_PUBLIC_KEY, point, pp);
    }
    if (!ok) return sw(resp, PIV_SW_SECURITY_STATUS);
    return emit(p, le, resp, resp_max);
}

// --- Yubico GET VERSION (INS FD) and GET SERIAL (INS F8) -------------------
int cmdGetVersion(uint8_t* resp, size_t resp_max, uint32_t le) {
    g_build[0] = PIV_VERSION_MAJOR;
    g_build[1] = PIV_VERSION_MINOR;
    g_build[2] = PIV_VERSION_PATCH;
    return emit(3, le, resp, resp_max);
}

int cmdGetSerial(uint8_t* resp, size_t resp_max, uint32_t le) {
    piv_state_t st;
    if (!g_backend->state_load(&st)) return sw(resp, PIV_SW_FILE_NOT_FOUND);
    memcpy(g_build, st.serial, PIV_SERIAL_LEN);
    return emit(PIV_SERIAL_LEN, le, resp, resp_max);
}

// --- Yubico SET MANAGEMENT KEY (INS FF) ------------------------------------
int cmdSetMgmtKey(const apdu_t* a, const uint8_t* data, size_t lc, uint8_t* resp) {
    if (!g_mgmt_authenticated) return sw(resp, PIV_SW_SECURITY_STATUS);
    if (a->p1 != PIV_SET_MGMT_P1 || (a->p2 != PIV_SET_MGMT_NO_TOUCH && a->p2 != PIV_SET_MGMT_TOUCH))
        return sw(resp, PIV_SW_INCORRECT_P1P2);
    // Data: <alg> 9B <len> <key>.
    if (lc < 3 || data[1] != PIV_KEY_9B) return sw(resp, PIV_SW_DATA_INVALID);
    const uint8_t alg = data[0];
    const uint8_t keyLen = data[2];
    if (pivMgmtKeyLen(alg) == 0 || keyLen != pivMgmtKeyLen(alg) || lc != 3u + keyLen)
        return sw(resp, PIV_SW_DATA_INVALID);
    if (!g_backend->mgmt_set_key(alg, data + 3, keyLen, a->p2 == PIV_SET_MGMT_TOUCH))
        return sw(resp, PIV_SW_SECURITY_STATUS);
    return sw(resp, PIV_SW_OK);
}

// --- Yubico IMPORT ASYMMETRIC KEY (INS FE) -----------------------------------
// P1 algorithm (P-256 only), P2 key slot, data 06 <scalar> [AA <PIN policy>]
// [AB <touch policy>].
int cmdImportKey(const apdu_t* a, const uint8_t* data, size_t lc, uint8_t* resp) {
    if (!g_mgmt_authenticated) return sw(resp, PIV_SW_SECURITY_STATUS);
    const uint8_t keyRef = a->p2;
    if (pivKeyIndex(keyRef, g_backend->retired_keys) < 0) return sw(resp, PIV_SW_WRONG_P1P2);
    if (a->p1 != PIV_ALG_ECC_P256) return sw(resp, PIV_SW_DATA_INVALID);
    const uint8_t* scalar = nullptr; size_t scalarLen = 0;
    uint8_t pinPolicy = 0;
    uint8_t touchPolicy = 0;
    if (!tlvFind(data, lc, PIV_TAG_EC_PRIVATE, &scalar, &scalarLen) || scalarLen != PIV_EC_SCALAR_LEN ||
        !parsePolicies(data, lc, keyRef, &pinPolicy, &touchPolicy) ||
        !g_backend->key_import(keyRef, scalar, pinPolicy, touchPolicy))
        return sw(resp, PIV_SW_DATA_INVALID);
    return sw(resp, PIV_SW_OK);
}

// --- Yubico RESET (INS FB) ---------------------------------------------------
// Needs a confirmation on the badge instead of a blocked PIN and PUK: the PIN
// is the badge PIN, and the card has no PUK.
int cmdReset(uint8_t* resp) {
    if (!g_backend->touch_confirm(PIV_TOUCH_RESET, 0, false)) return sw(resp, PIV_SW_CONDITIONS);
    const bool erased = g_backend->reset();
    g_pin_verified = false;
    g_pin_just_verified = false;
    g_mgmt_authenticated = false;
    g_witness_valid = false;
    return sw(resp, erased ? PIV_SW_OK : PIV_SW_SECURITY_STATUS);
}

// --- Dispatch --------------------------------------------------------------
int dispatch(const apdu_t* a, const uint8_t* data, size_t lc,
             uint8_t* resp, size_t resp_max) {
    switch (a->ins) {
        case PIV_INS_SELECT:
            return cmdSelect(a, data, lc, resp, resp_max);
        case PIV_INS_GET_DATA:
            return cmdGetData(data, lc, resp, resp_max, a->le);
        case PIV_INS_VERIFY: {
            const int n = cmdVerify(a, data, lc, resp);
            if (a->p1 == PIV_VERIFY_P1 && a->p2 == PIV_KEY_PIN && lc > 0) reportPinCheck(resp, n);
            return n;
        }
        case PIV_INS_GENERAL_AUTH:
            return cmdGeneralAuth(a, data, lc, resp, resp_max, a->le);
        case PIV_INS_GENERATE_KEYPAIR:
            return cmdGenerate(a, data, lc, resp, resp_max, a->le);
        case PIV_INS_PUT_DATA:
            return reported(FEEDBACK_OP_SETTINGS, cmdPutData(data, lc, resp), resp);
        case PIV_INS_GET_METADATA:
            return cmdGetMetadata(a, resp, resp_max, a->le);
        case PIV_INS_SET_MGMT_KEY:
            return reported(FEEDBACK_OP_SETTINGS, cmdSetMgmtKey(a, data, lc, resp), resp);
        case PIV_INS_GET_VERSION:
            return cmdGetVersion(resp, resp_max, a->le);
        case PIV_INS_GET_SERIAL:
            return cmdGetSerial(resp, resp_max, a->le);
        case PIV_INS_CHANGE_REFERENCE:
            return cmdChangeReference(a, data, lc, resp);
        case PIV_INS_IMPORT_KEY:
            return reported(FEEDBACK_OP_KEY_IMPORT, cmdImportKey(a, data, lc, resp), resp);
        case PIV_INS_RESET:
            return reported(FEEDBACK_OP_RESET, cmdReset(resp), resp);
        // No PUK (reported blocked), no attestation key, and the badge PIN
        // keeps its own retry counters: fixed answers.
        case PIV_INS_RESET_RETRY:
            return reported(FEEDBACK_OP_CHANGE_PIN, sw(resp, PIV_SW_AUTH_BLOCKED), resp);
        case PIV_INS_ATTEST:
            return sw(resp, PIV_SW_REF_NOT_FOUND);
        case PIV_INS_SET_PIN_RETRIES:
            return reported(FEEDBACK_OP_SETTINGS, sw(resp, PIV_SW_CONDITIONS), resp);
        default:
            return sw(resp, PIV_SW_INS_NOT_SUPPORTED);
    }
}

int processApdu(const uint8_t* cmd, size_t cmd_len, uint8_t* resp, size_t resp_max) {
    if (!g_backend || resp_max < 2) return sw(resp, PIV_SW_INS_NOT_SUPPORTED);
    apdu_t a;
    const bool parsed = apdu_parse(cmd, cmd_len, &a);

    // GET RESPONSE drains the pending response; every other command drops it.
    if (parsed && a.cla == CLA_ISO7816 && a.ins == PIV_INS_GET_RESPONSE)
        return resp_chain_get_response(&g_out, &a, resp, resp_max);
    resp_chain_clear(&g_out);
    if (!parsed) return sw(resp, PIV_SW_WRONG_LENGTH);
    if (a.cla != CLA_ISO7816 && a.cla != CLA_CHAIN) {
        resetChain();
        return sw(resp, PIV_SW_CLA_NOT_SUPPORTED);
    }

    // A command that does not continue the open chain abandons it.
    if (g_chain_open && (a.ins != g_chain_ins || a.p1 != g_chain_p1 || a.p2 != g_chain_p2))
        resetChain();

    // Command chaining: accumulate the data field of non-final blocks.
    if (a.cla == CLA_CHAIN) {
        if (!g_chain_open) {
            g_chain_open = true;
            g_chain_ins = a.ins; g_chain_p1 = a.p1; g_chain_p2 = a.p2;
        }
        if (!appendChain(&a)) {
            resetChain();
            return sw(resp, PIV_SW_WRONG_LENGTH);
        }
        return sw(resp, PIV_SW_OK);
    }

    // Final block: splice any accumulated chain in front of this data.
    const uint8_t* data = a.data;
    size_t lc = a.lc;
    if (g_chain_open) {
        if (!appendChain(&a)) {
            resetChain();
            return sw(resp, PIV_SW_WRONG_LENGTH);
        }
        data = g_chain;
        lc = g_chain_len;
    }

    // A wrong PIN or a PIN change elsewhere ends the verified PIN.
    const uint32_t pin_epoch = g_backend->pin_epoch();
    if (pin_epoch != g_pin_epoch_seen) {
        g_pin_epoch_seen = pin_epoch;
        g_pin_verified = false;
        g_pin_just_verified = false;
    }

    // PIN-always: only the command right after a successful VERIFY may use it.
    g_pin_always_ok = g_pin_just_verified;
    g_pin_just_verified = false;
    int r = dispatch(&a, data, lc, resp, resp_max);
    g_pin_always_ok = false;
    resetChain();
    return r;
}

// Commands the badge lock refuses: RESET, authentication with the public
// factory management key, and the use of a key whose policies ask for neither
// a PIN nor a touch.
bool refusedWhileLocked(const apdu_t* a) {
    if (a->ins == PIV_INS_RESET) return true;
    if (a->ins != PIV_INS_GENERAL_AUTH) return false;
    piv_state_t st;
    if (!g_backend || !g_backend->state_load(&st)) return true;
    if (a->p2 == PIV_KEY_9B) return st.mgmt_is_default != 0;
    const int idx = pivKeyIndex(a->p2, g_backend->retired_keys);
    return idx >= 0 && pinPolicyOf(st, a->p2, idx) == PIV_PIN_POLICY_NEVER &&
           touchPolicyOf(st, idx) == PIV_TOUCH_POLICY_NEVER;
}

void deselect() {
    g_pin_verified = false;
    g_pin_just_verified = false;
    g_pin_always_ok = false;
    g_mgmt_authenticated = false;
    g_witness_valid = false;
    memset(g_witness, 0, sizeof(g_witness));
    resetChain();
    resp_chain_clear(&g_out);
}

} // namespace
} // namespace cdc::mod_piv

// --- C surface -------------------------------------------------------------
using namespace cdc::mod_piv;

extern "C" void piv_set_backend(const piv_backend_t* backend) {
    g_backend = backend;
}

extern "C" uint8_t piv_key_touch_policy(uint8_t key_ref) {
    const int idx = pivKeyIndex(key_ref, g_backend->retired_keys);
    piv_state_t st;
    if (idx < 0 || !g_backend->state_load(&st) || st.key_origin[idx] == PIV_ORIGIN_NONE) {
        return PIV_TOUCH_POLICY_DEFAULT;
    }
    return touchPolicyOf(st, idx);
}

extern "C" bool piv_touch_policy_stricter(uint8_t current, uint8_t next) {
    return touchRank(current) >= 0 && touchRank(next) > touchRank(current);
}

extern "C" bool piv_raise_touch_policy(uint8_t key_ref, uint8_t policy) {
    const uint8_t current = piv_key_touch_policy(key_ref);
    const bool ok = piv_touch_policy_stricter(current, policy) &&
                    g_backend->key_set_touch(key_ref, policy);
    feedback_report(FEEDBACK_SVC_PIV, FEEDBACK_OP_POLICY, ok ? FEEDBACK_OK : FEEDBACK_FAILED);
    return ok;
}

extern "C" const scard_applet_t* piv_applet(void) {
    static const scard_applet_t applet = {
        "piv",
        kPivAid,
        PIV_AID_LEN,
        processApdu,
        deselect,
        refusedWhileLocked,
        FEEDBACK_SVC_PIV,
    };
    return &applet;
}
