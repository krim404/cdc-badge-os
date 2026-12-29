/*
 * YKOATH protocol state machine. See OathApplet.h for the backend seam.
 * Reference: https://developers.yubico.com/OATH/YKOATH_Protocol.html
 */

#include "OathApplet.h"
#include "cdc_core/Crypto.h"
#include "cdc_core/feedback_report.h"
#include "cdc_core/usb_applet_lock.h"
#include "cdc_scard/apdu.h"
#include "cdc_scard/mgmt.h"
#include "cdc_scard/resp_chain.h"

#include <mbedtls/platform_util.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#if defined(__has_include)
#  if __has_include(<esp_attr.h>)
#    include <esp_attr.h>
#  endif
#endif
#ifndef EXT_RAM_BSS_ATTR
#  define EXT_RAM_BSS_ATTR
#endif

namespace {

// --- YKOATH constants ------------------------------------------------------
constexpr uint8_t INS_PUT = 0x01;
constexpr uint8_t INS_DELETE = 0x02;
constexpr uint8_t INS_SET_CODE = 0x03;
constexpr uint8_t INS_RESET = 0x04;
constexpr uint8_t INS_RENAME = 0x05;
constexpr uint8_t INS_LIST = 0xA1;
constexpr uint8_t INS_CALCULATE = 0xA2;
constexpr uint8_t INS_VALIDATE = 0xA3;
constexpr uint8_t INS_CALCULATE_ALL = 0xA4;
constexpr uint8_t INS_SEND_REMAINING = 0xA5;
// ISO SELECT is INS 0xA4 (same byte as CALCULATE ALL); disambiguated by P1=0x04.
constexpr uint8_t INS_ISO_SELECT = 0xA4;
constexpr uint8_t SELECT_BY_AID = 0x04;
constexpr uint8_t RESET_P1 = 0xDE;
constexpr uint8_t RESET_P2 = 0xAD;
constexpr uint8_t P2_FULL = 0x00;
constexpr uint8_t P2_TRUNCATED = 0x01;

constexpr uint8_t TAG_NAME = 0x71;
constexpr uint8_t TAG_NAME_LIST = 0x72;
constexpr uint8_t TAG_KEY = 0x73;
constexpr uint8_t TAG_CHALLENGE = 0x74;
constexpr uint8_t TAG_FULL_RESP = 0x75;
constexpr uint8_t TAG_TRUNC_RESP = 0x76;
constexpr uint8_t TAG_HOTP = 0x77;
constexpr uint8_t TAG_PROPERTY = 0x78;
constexpr uint8_t TAG_VERSION = 0x79;
constexpr uint8_t TAG_IMF = 0x7A;
constexpr uint8_t TAG_ALGO = 0x7B;
constexpr uint8_t TAG_TOUCH = 0x7C;

constexpr uint8_t TYPE_HOTP = 0x10;
constexpr uint8_t TYPE_TOTP = 0x20;
constexpr uint8_t TYPE_MASK = 0xF0;
constexpr uint8_t ALGO_MASK = 0x0F;
constexpr uint8_t ALGO_MIN = 1;  // HMAC-SHA1
constexpr uint8_t ALGO_MAX = 3;  // HMAC-SHA512

constexpr uint8_t PROP_TOUCH = 0x02;

constexpr uint8_t LEN_TWO_BYTES = 0x81;  // DER: the length follows in one byte

constexpr size_t CHALLENGE_LEN = 8;
constexpr size_t HMAC_SHA1_LEN = 20;
constexpr size_t AKEY_LEN = 16;
constexpr size_t IMF_LEN = 4;
constexpr size_t TRUNC_LEN = 4;
constexpr uint32_t DEFAULT_PERIOD = 30;
// Longest credential name the protocol carries (PUT name).
constexpr size_t MAX_NAME_LEN = OATH_META_NAME_MAX;
constexpr size_t MAX_SECRET_LEN = 64;
// Largest CALCULATE ALL item: name TLV plus a full SHA-512 response TLV.
constexpr size_t MAX_ITEM_LEN = 2 + MAX_NAME_LEN + 2 + 1 + OATH_MAX_HMAC_LEN;

constexpr uint16_t SW_OK = 0x9000;
constexpr uint16_t SW_NO_SPACE = 0x6A84;
constexpr uint16_t SW_AUTH_REQUIRED = 0x6982;
constexpr uint16_t SW_WRONG_SYNTAX = 0x6A80;
constexpr uint16_t SW_NO_SUCH_OBJECT = 0x6984;
constexpr uint16_t SW_NOT_SATISFIED = 0x6985;
constexpr uint16_t SW_WRONG_P1P2 = 0x6A86;
// Never 6581 (memory failure): ykman deletes an account that answers it.
constexpr uint16_t SW_GENERIC_ERROR = 0x6F00;
constexpr uint16_t SW_WRONG_LENGTH = 0x6700;
constexpr uint16_t SW_INS_NOT_SUPPORTED = 0x6D00;
constexpr uint16_t SW_MORE_DATA = 0x6100;  // low byte: remaining length
constexpr uint16_t SW1_MASK = 0xFF00;

// OathType mirrors mod_2fa/OathStore.h.
constexpr uint8_t OTYPE_TOTP = 0;
constexpr uint8_t OTYPE_HOTP = 1;
constexpr uint8_t OTYPE_CR = 2;
constexpr uint8_t OFLAG_TOUCH = 0x01;

// Failed VALIDATE attempts after which the locked badge refuses VALIDATE.
constexpr uint8_t MAX_LOCKED_VALIDATE_FAILURES = 5;

const oath_backend_t* g_be = nullptr;

// Session state.
bool g_validated = false;
uint8_t g_sel_challenge[CHALLENGE_LEN];
// VALIDATE attempts one SELECT challenge serves: a host that tries a
// remembered password first asks for the right one without a new SELECT.
constexpr uint8_t CHALLENGE_ATTEMPTS = 2;
uint8_t g_challenge_attempts = 0;  // left for g_sel_challenge

// Failed VALIDATE attempts since the last success or the last lock of the
// applets. RAM only; SELECT and a card reset keep it.
uint8_t g_validate_failures = 0;
uint32_t g_failures_lock_count = 0;  // usb_applets_lock_count() they belong to

uint8_t& validate_failures() {
    const uint32_t locks = usb_applets_lock_count();
    if (locks != g_failures_lock_count) {
        g_failures_lock_count = locks;
        g_validate_failures = 0;
    }
    return g_validate_failures;
}

// Response under construction and, while chained, its unsent remainder.
EXT_RAM_BSS_ATTR uint8_t g_build[OATH_MAX_CREDENTIALS * MAX_ITEM_LEN];
size_t g_build_len = 0;
resp_chain_t g_out = {g_build, 0, 0};

int sw(uint8_t* resp, uint16_t s) {
    resp[0] = static_cast<uint8_t>(s >> 8);
    resp[1] = static_cast<uint8_t>(s);
    return 2;
}

uint16_t status_word(const uint8_t* resp, int n) {
    return static_cast<uint16_t>((resp[n - 2] << 8) | resp[n - 1]);
}

// Outcome of the response resp[0, n): 9000 or the 61xx of a response sent in
// parts succeeded.
feedback_result_t outcome(int n, const uint8_t* resp) {
    const uint16_t s = status_word(resp, n);
    return s == SW_OK || (s & SW1_MASK) == SW_MORE_DATA ? FEEDBACK_OK : FEEDBACK_FAILED;
}

// Reports op to the badge user with the outcome of resp[0, n). Returns n.
int reported(feedback_op_t op, int n, const uint8_t* resp) {
    feedback_report(FEEDBACK_SVC_OATH, op, outcome(n, resp));
    return n;
}

// Reports a CALCULATE or CALCULATE ALL once per host session
// (feedback_report_session()). Returns n.
int reported_code(int n, const uint8_t* resp) {
    feedback_report_session(FEEDBACK_SVC_OATH, FEEDBACK_OP_CODE, outcome(n, resp));
    return n;
}

// Reports op as failed and answers that the user did not confirm it.
int refused(feedback_op_t op, uint8_t* resp) {
    feedback_report(FEEDBACK_SVC_OATH, op, FEEDBACK_FAILED);
    return sw(resp, SW_NOT_SATISFIED);
}

// Clears the response buffer and drops any unsent remainder.
void clear_build() {
    resp_chain_clear(&g_out);
    mbedtls_platform_zeroize(g_build, g_build_len);
    g_build_len = 0;
}

void wipe(void* p, size_t n) { mbedtls_platform_zeroize(p, n); }

bool ct_equal(const uint8_t* a, const uint8_t* b, size_t n) { return cdc::crypto::equalConstTime(a, b, n); }

// TLV write with 1-byte length (YKOATH lengths never exceed one byte per item).
bool put_tlv(size_t* pos, uint8_t tag, const uint8_t* val, size_t len) {
    if (*pos + 2 + len > sizeof(g_build) || len > 0xFF) return false;
    g_build[(*pos)++] = tag;
    g_build[(*pos)++] = static_cast<uint8_t>(len);
    if (len && val) memcpy(g_build + *pos, val, len);
    *pos += len;
    if (*pos > g_build_len) g_build_len = *pos;
    return true;
}

// Reads a DER length of one byte, or 81 and one byte, at buf[*p] and moves *p
// behind it. False for every other form and when the value exceeds buf.
bool read_len(const uint8_t* buf, size_t len, size_t* p, size_t* valLen) {
    if (*p >= len || buf[*p] > LEN_TWO_BYTES) return false;
    if (buf[*p] == LEN_TWO_BYTES && ++*p >= len) return false;
    *valLen = buf[(*p)++];
    return *valLen <= len - *p;
}

bool find_tlv(const uint8_t* buf, size_t len, uint8_t tag,
              const uint8_t** valOut, size_t* lenOut) {
    size_t p = 0;
    while (p + 2 <= len) {
        uint8_t t = buf[p++];
        size_t l = 0;
        if (!read_len(buf, len, &p, &l)) return false;
        if (t == tag) {
            if (valOut) *valOut = buf + p;
            if (lenOut) *lenOut = l;
            return true;
        }
        p += l;
    }
    return false;
}

// Sends g_build[0, len) with Le-sized chaining; the remainder stays in
// g_build for SEND REMAINING.
int emit(size_t len, uint32_t le, uint8_t* resp, size_t resp_max) {
    const int n = resp_chain_emit(&g_out, len, le, resp, resp_max);
    if (g_out.len == 0) clear_build();
    return n;
}

// SEND REMAINING is the YKOATH form of ISO GET RESPONSE.
int cmd_send_remaining(const apdu_t* a, uint8_t* resp, size_t resp_max) {
    return resp_chain_get_response(&g_out, a, resp, resp_max);
}

// --- name mapping ----------------------------------------------------------
// Builds the YKOATH credential name "[period/]issuer:account". The period
// prefix appears for TOTP when it differs from 30 seconds, or always when
// forcePeriod is set.
size_t build_yk_name(const oath_meta_t* m, bool forcePeriod, char* out, size_t cap) {
    size_t p = 0;
    if (m->type == OTYPE_TOTP && (forcePeriod || m->period != DEFAULT_PERIOD)) {
        int n = snprintf(out + p, cap - p, "%u/", static_cast<unsigned>(m->period));
        if (n > 0) p += static_cast<size_t>(n);
    }
    if (m->issuer[0]) {
        int n = snprintf(out + p, cap - p, "%s:", m->issuer);
        if (n > 0) p += static_cast<size_t>(n);
    }
    int n = snprintf(out + p, cap - p, "%s", m->name);
    if (n > 0) p += static_cast<size_t>(n);
    return p < cap ? p : cap - 1;
}

// Parses a YKOATH name into period / issuer / account. The "<digits>/" period
// prefix exists only for TOTP. Returns false when a field does not fit the
// store or the period prefix is not a positive number.
bool parse_yk_name(const uint8_t* name, size_t len, bool totp, uint32_t* period,
                   char* issuer, size_t issuerCap, char* account, size_t accountCap) {
    char buf[MAX_NAME_LEN + 1];
    if (len == 0 || len > MAX_NAME_LEN || memchr(name, '\0', len)) return false;
    memcpy(buf, name, len);
    buf[len] = '\0';

    char* cur = buf;
    *period = DEFAULT_PERIOD;
    char* slash = totp ? strchr(cur, '/') : nullptr;
    if (slash) {
        bool allDigits = slash > cur;
        for (char* c = cur; c < slash; c++) {
            if (*c < '0' || *c > '9') { allDigits = false; break; }
        }
        if (allDigits) {
            *slash = '\0';
            unsigned long v = strtoul(cur, nullptr, 10);
            if (v == 0 || v > UINT32_MAX) return false;
            *period = static_cast<uint32_t>(v);
            cur = slash + 1;
        }
    }

    issuer[0] = '\0';
    char* colon = strchr(cur, ':');
    if (colon) {
        size_t ilen = static_cast<size_t>(colon - cur);
        if (ilen >= issuerCap) return false;
        memcpy(issuer, cur, ilen);
        issuer[ilen] = '\0';
        cur = colon + 1;
    }
    size_t alen = strlen(cur);
    if (alen == 0 || alen >= accountCap) return false;
    memcpy(account, cur, alen + 1);
    return true;
}

uint8_t type_algo_byte(const oath_meta_t* m) {
    uint8_t hi = (m->type == OTYPE_HOTP) ? TYPE_HOTP : TYPE_TOTP;
    uint8_t lo = static_cast<uint8_t>((m->algorithm & ALGO_MASK) + ALGO_MIN);
    return hi | lo;
}

// Finds the TOTP/HOTP credential the request names. A TOTP name matches with
// or without an explicit default period prefix.
bool find_by_yk_name(const uint8_t* name, size_t len, uint16_t* slotOut, oath_meta_t* metaOut) {
    uint16_t cap = g_be->capacity();
    for (uint16_t s = 0; s < cap; s++) {
        oath_meta_t m;
        if (!g_be->read(s, &m) || !m.used || m.type == OTYPE_CR) continue;
        char yk[MAX_NAME_LEN + 1];
        size_t n = build_yk_name(&m, false, yk, sizeof(yk));
        bool match = n == len && memcmp(yk, name, len) == 0;
        if (!match && m.type == OTYPE_TOTP) {
            n = build_yk_name(&m, true, yk, sizeof(yk));
            match = n == len && memcmp(yk, name, len) == 0;
        }
        if (match) {
            *slotOut = s;
            if (metaOut) *metaOut = m;
            return true;
        }
    }
    return false;
}

// Finds the TOTP/HOTP credential a PUT with this label and issuer replaces.
bool find_account(const char* name, const char* issuer, oath_meta_t* out) {
    const uint16_t cap = g_be->capacity();
    for (uint16_t s = 0; s < cap; s++) {
        if (g_be->read(s, out) && out->used && out->type != OTYPE_CR && strcmp(out->name, name) == 0 &&
            strcmp(out->issuer, issuer) == 0)
            return true;
    }
    return false;
}

// RFC 4226 section 5.3 dynamic truncation, MSB masked, before the modulo.
void truncate_hmac(const uint8_t* hmac, size_t len, uint8_t out[TRUNC_LEN]) {
    size_t offset = hmac[len - 1] & 0x0F;
    out[0] = static_cast<uint8_t>(hmac[offset] & 0x7F);
    out[1] = hmac[offset + 1];
    out[2] = hmac[offset + 2];
    out[3] = hmac[offset + 3];
}

// Appends the response TLV (75 full or 76 truncated) for a computed HMAC.
bool put_response(size_t* pos, bool truncated, uint8_t digits, const uint8_t* hmac, size_t len) {
    uint8_t val[1 + OATH_MAX_HMAC_LEN];
    val[0] = digits;
    size_t n = 1;
    if (truncated) {
        truncate_hmac(hmac, len, val + 1);
        n += TRUNC_LEN;
    } else {
        memcpy(val + 1, hmac, len);
        n += len;
    }
    bool ok = put_tlv(pos, truncated ? TAG_TRUNC_RESP : TAG_FULL_RESP, val, n);
    wipe(val, sizeof(val));
    return ok;
}

// --- commands --------------------------------------------------------------
int cmd_select(uint8_t* resp, size_t resp_max, uint32_t le) {
    uint8_t devid[8];
    g_be->devId(devid);
    uint8_t akey[AKEY_LEN];
    const oath_akey_t keyState = g_be->akeyGet(akey);
    const bool locked = keyState != OATH_AKEY_NONE;
    wipe(akey, sizeof(akey));
    g_validated = !locked;
    g_challenge_attempts = 0;
    if (keyState == OATH_AKEY_UNREADABLE) return sw(resp, SW_GENERIC_ERROR);

    size_t p = 0;
    static const uint8_t kVersion[3] = {SCARD_YK_VERSION_MAJOR, SCARD_YK_VERSION_MINOR,
                                        SCARD_YK_VERSION_PATCH};
    put_tlv(&p, TAG_VERSION, kVersion, sizeof(kVersion));
    put_tlv(&p, TAG_NAME, devid, sizeof(devid));
    if (locked) {
        if (!g_be->rng(g_sel_challenge, CHALLENGE_LEN)) {
            clear_build();
            return sw(resp, SW_GENERIC_ERROR);
        }
        g_challenge_attempts = CHALLENGE_ATTEMPTS;
        put_tlv(&p, TAG_CHALLENGE, g_sel_challenge, CHALLENGE_LEN);
        uint8_t algo = TYPE_TOTP | ALGO_MIN;  // HMAC-SHA1
        put_tlv(&p, TAG_ALGO, &algo, 1);
    }
    return emit(p, le, resp, resp_max);
}

// PUT data: 71 name, 73 key, then optional 78 property (tag and one property
// byte, no length) and 7A IMF in any order.
struct PutRequest {
    const uint8_t* name; size_t nameLen;
    const uint8_t* key; size_t keyLen;
    uint8_t property;
    bool hasImf;
    uint32_t imf;
};

bool parse_put(const uint8_t* data, size_t lc, PutRequest* r) {
    memset(r, 0, sizeof(*r));
    size_t p = 0;
    while (p < lc) {
        uint8_t tag = data[p++];
        if (tag == TAG_PROPERTY) {
            if (p >= lc) return false;
            r->property = data[p++];
            continue;
        }
        size_t len = 0;
        if (!read_len(data, lc, &p, &len)) return false;
        switch (tag) {
            case TAG_NAME: r->name = data + p; r->nameLen = len; break;
            case TAG_KEY:  r->key = data + p;  r->keyLen = len;  break;
            case TAG_IMF:
                if (len != IMF_LEN) return false;
                r->hasImf = true;
                r->imf = (static_cast<uint32_t>(data[p]) << 24) | (static_cast<uint32_t>(data[p + 1]) << 16) |
                         (static_cast<uint32_t>(data[p + 2]) << 8) | data[p + 3];
                break;
            default: return false;
        }
        p += len;
    }
    return r->name && r->key;
}

int cmd_put(const uint8_t* data, size_t lc, uint8_t* resp) {
    PutRequest r;
    // Key: type|algorithm byte, digits byte, at least one secret byte.
    if (!parse_put(data, lc, &r) || r.keyLen < 3 || r.keyLen - 2 > MAX_SECRET_LEN ||
        (r.property & ~PROP_TOUCH) != 0)
        return sw(resp, SW_WRONG_SYNTAX);

    uint8_t typeNib = r.key[0] & TYPE_MASK;
    uint8_t algoNib = r.key[0] & ALGO_MASK;
    if ((typeNib != TYPE_HOTP && typeNib != TYPE_TOTP) || algoNib < ALGO_MIN || algoNib > ALGO_MAX)
        return sw(resp, SW_WRONG_SYNTAX);
    uint8_t type = (typeNib == TYPE_HOTP) ? OTYPE_HOTP : OTYPE_TOTP;

    uint32_t period = DEFAULT_PERIOD;
    char issuer[OATH_META_ISSUER_MAX + 1];
    char account[OATH_META_NAME_MAX + 1];
    if (!parse_yk_name(r.name, r.nameLen, type == OTYPE_TOTP, &period,
                       issuer, sizeof(issuer), account, sizeof(account)))
        return sw(resp, SW_WRONG_SYNTAX);

    uint8_t flags = (r.property & PROP_TOUCH) ? OFLAG_TOUCH : 0;
    uint64_t counter = (type == OTYPE_HOTP && r.hasImf) ? r.imf : 0;

    const uint8_t algorithm = static_cast<uint8_t>(algoNib - ALGO_MIN);
    if (!g_be->valid(type, account, issuer, r.key[1], period, algorithm))
        return sw(resp, SW_WRONG_SYNTAX);

    oath_meta_t existing;
    if (find_account(account, issuer, &existing)) {
        char yk[MAX_NAME_LEN + 1];
        build_yk_name(&existing, false, yk, sizeof(yk));
        if (!g_be->confirm(OATH_CONFIRM_REPLACE, yk, nullptr)) return refused(FEEDBACK_OP_KEY_UPDATE, resp);
    }

    switch (g_be->put(type, account, issuer, r.key + 2, static_cast<uint8_t>(r.keyLen - 2),
                      r.key[1], period, algorithm, counter, flags)) {
        case OATH_PUT_OK:       return sw(resp, SW_OK);
        case OATH_PUT_NO_SPACE: return sw(resp, SW_NO_SPACE);
        default:                return sw(resp, SW_GENERIC_ERROR);
    }
}

int cmd_delete(const uint8_t* data, size_t lc, uint8_t* resp) {
    const uint8_t* name = nullptr; size_t nameLen = 0;
    if (!find_tlv(data, lc, TAG_NAME, &name, &nameLen)) return sw(resp, SW_WRONG_SYNTAX);
    uint16_t slot = 0;
    oath_meta_t m;
    if (!find_by_yk_name(name, nameLen, &slot, &m)) return sw(resp, SW_NO_SUCH_OBJECT);
    char yk[MAX_NAME_LEN + 1];
    build_yk_name(&m, false, yk, sizeof(yk));
    if (!g_be->confirm(OATH_CONFIRM_DELETE, yk, nullptr)) return refused(FEEDBACK_OP_KEY_DELETE, resp);
    // The badge can edit the store during the prompt.
    if (!find_by_yk_name(name, nameLen, &slot, nullptr)) return sw(resp, SW_NO_SUCH_OBJECT);
    if (!g_be->remove(slot)) return sw(resp, SW_GENERIC_ERROR);
    return sw(resp, SW_OK);
}

// RENAME data: 71 current name, 71 new name.
int cmd_rename(const uint8_t* data, size_t lc, uint8_t* resp) {
    if (lc < 2 || data[0] != TAG_NAME) return sw(resp, SW_WRONG_SYNTAX);
    size_t oldLen = data[1];
    size_t next = 2 + oldLen;
    if (next + 2 > lc || data[next] != TAG_NAME || next + 2 + data[next + 1] != lc)
        return sw(resp, SW_WRONG_SYNTAX);
    const uint8_t* newName = data + next + 2;
    size_t newLen = data[next + 1];

    uint16_t slot = 0;
    oath_meta_t m;
    if (!find_by_yk_name(data + 2, oldLen, &slot, &m)) return sw(resp, SW_NO_SUCH_OBJECT);
    uint16_t other = 0;
    if (find_by_yk_name(newName, newLen, &other, nullptr) && other != slot)
        return sw(resp, SW_WRONG_SYNTAX);

    uint32_t period = DEFAULT_PERIOD;
    char issuer[OATH_META_ISSUER_MAX + 1];
    char account[OATH_META_NAME_MAX + 1];
    if (!parse_yk_name(newName, newLen, m.type == OTYPE_TOTP, &period,
                       issuer, sizeof(issuer), account, sizeof(account)) ||
        !g_be->valid(m.type, account, issuer, m.digits, period, m.algorithm))
        return sw(resp, SW_WRONG_SYNTAX);
    char current[MAX_NAME_LEN + 1];
    char renamed[MAX_NAME_LEN + 1];
    build_yk_name(&m, false, current, sizeof(current));
    memcpy(renamed, newName, newLen);
    renamed[newLen] = '\0';
    if (!g_be->confirm(OATH_CONFIRM_RENAME, current, renamed)) return sw(resp, SW_NOT_SATISFIED);
    // The badge can edit the store during the prompt.
    if (!find_by_yk_name(data + 2, oldLen, &slot, nullptr)) return sw(resp, SW_NO_SUCH_OBJECT);
    if (find_by_yk_name(newName, newLen, &other, nullptr) && other != slot)
        return sw(resp, SW_WRONG_SYNTAX);
    if (!g_be->rename(slot, account, issuer, period)) return sw(resp, SW_GENERIC_ERROR);
    return sw(resp, SW_OK);
}

int cmd_list(uint8_t* resp, size_t resp_max, uint32_t le) {
    size_t p = 0;
    uint16_t cap = g_be->capacity();
    for (uint16_t s = 0; s < cap; s++) {
        oath_meta_t m;
        if (!g_be->read(s, &m) || !m.used || m.type == OTYPE_CR) continue;
        uint8_t entry[1 + MAX_NAME_LEN + 1];
        entry[0] = type_algo_byte(&m);
        size_t n = build_yk_name(&m, false, reinterpret_cast<char*>(entry + 1), sizeof(entry) - 1);
        if (!put_tlv(&p, TAG_NAME_LIST, entry, 1 + n)) {
            clear_build();
            return sw(resp, SW_GENERIC_ERROR);
        }
    }
    return emit(p, le, resp, resp_max);
}

int cmd_calculate(const apdu_t* a, uint8_t* resp, size_t resp_max) {
    if (a->p2 != P2_FULL && a->p2 != P2_TRUNCATED) return sw(resp, SW_WRONG_P1P2);
    const uint8_t* name = nullptr; size_t nameLen = 0;
    const uint8_t* chal = nullptr; size_t chalLen = 0;
    if (!find_tlv(a->data, a->lc, TAG_NAME, &name, &nameLen) ||
        !find_tlv(a->data, a->lc, TAG_CHALLENGE, &chal, &chalLen) || chalLen > CHALLENGE_LEN)
        return sw(resp, SW_WRONG_SYNTAX);
    uint16_t slot = 0;
    oath_meta_t m;
    if (!find_by_yk_name(name, nameLen, &slot, &m)) return sw(resp, SW_NO_SUCH_OBJECT);
    // TOTP needs the host's 8-byte time step; HOTP ignores the challenge.
    if (m.type == OTYPE_TOTP && chalLen != CHALLENGE_LEN) return sw(resp, SW_WRONG_SYNTAX);

    if (m.flags & OFLAG_TOUCH) {
        char yk[MAX_NAME_LEN + 1];
        memcpy(yk, name, nameLen);
        yk[nameLen] = '\0';
        if (!g_be->confirm(OATH_CONFIRM_CODE, yk, nullptr)) return sw(resp, SW_AUTH_REQUIRED);
        // The badge can edit the store during the prompt: the code belongs to
        // the account the prompt named.
        if (!find_by_yk_name(name, nameLen, &slot, &m)) return sw(resp, SW_NO_SUCH_OBJECT);
    }

    uint8_t challenge[CHALLENGE_LEN] = {};
    memcpy(challenge, chal, chalLen);
    uint8_t hmac[OATH_MAX_HMAC_LEN];
    size_t hmacLen = 0;
    uint8_t digits = 0;
    if (!g_be->calculate(slot, challenge, hmac, &hmacLen, &digits)) return sw(resp, SW_GENERIC_ERROR);

    size_t p = 0;
    bool ok = put_response(&p, a->p2 == P2_TRUNCATED, digits, hmac, hmacLen);
    wipe(hmac, sizeof(hmac));
    if (!ok) {
        clear_build();
        return sw(resp, SW_GENERIC_ERROR);
    }
    return emit(p, a->le, resp, resp_max);
}

// The protocol has no entry for an account that cannot be calculated: it is
// left out here and stays in LIST. The command fails only when nothing is left.
int cmd_calculate_all(const apdu_t* a, uint8_t* resp, size_t resp_max) {
    if (a->p2 != P2_FULL && a->p2 != P2_TRUNCATED) return sw(resp, SW_WRONG_P1P2);
    const uint8_t* chal = nullptr; size_t chalLen = 0;
    if (!find_tlv(a->data, a->lc, TAG_CHALLENGE, &chal, &chalLen) || chalLen != CHALLENGE_LEN)
        return sw(resp, SW_WRONG_SYNTAX);

    size_t p = 0;
    bool ok = true;
    bool computed = false;
    bool skipped = false;
    uint16_t cap = g_be->capacity();
    for (uint16_t s = 0; ok && s < cap; s++) {
        oath_meta_t m;
        if (!g_be->read(s, &m) || !m.used || m.type == OTYPE_CR) continue;
        char yk[MAX_NAME_LEN + 1];
        size_t n = build_yk_name(&m, false, yk, sizeof(yk));

        // HOTP and touch credentials carry only their digit count.
        if (m.type == OTYPE_HOTP || (m.flags & OFLAG_TOUCH)) {
            ok = put_tlv(&p, TAG_NAME, reinterpret_cast<const uint8_t*>(yk), n) &&
                 put_tlv(&p, m.type == OTYPE_HOTP ? TAG_HOTP : TAG_TOUCH, &m.digits, 1);
            continue;
        }
        uint8_t hmac[OATH_MAX_HMAC_LEN];
        size_t hmacLen = 0;
        uint8_t digits = 0;
        if (!g_be->calculate(s, chal, hmac, &hmacLen, &digits)) {
            wipe(hmac, sizeof(hmac));
            skipped = true;
            continue;
        }
        ok = put_tlv(&p, TAG_NAME, reinterpret_cast<const uint8_t*>(yk), n) &&
             put_response(&p, a->p2 == P2_TRUNCATED, digits, hmac, hmacLen);
        wipe(hmac, sizeof(hmac));
        computed = true;
    }
    if (!ok || (skipped && p == 0)) {
        clear_build();
        return reported_code(sw(resp, SW_GENERIC_ERROR), resp);
    }
    const int n = emit(p, a->le, resp, resp_max);
    if (skipped) feedback_report(FEEDBACK_SVC_OATH, FEEDBACK_OP_CODE, FEEDBACK_FAILED);
    return computed ? reported_code(n, resp) : n;
}

// The first access key opens the applet on the locked badge, so storing it
// needs a confirmation on the badge.
bool first_key_confirmed() {
    uint8_t akey[AKEY_LEN];
    const bool keySet = g_be->akeyGet(akey) == OATH_AKEY_SET;
    wipe(akey, sizeof(akey));
    return keySet || g_be->confirm(OATH_CONFIRM_FIRST_KEY, nullptr, nullptr);
}

int cmd_set_code(const uint8_t* data, size_t lc, uint8_t* resp) {
    const uint8_t* key = nullptr; size_t keyLen = 0;
    if (lc == 0) {
        g_be->akeyClear();
        return sw(resp, SW_OK);
    }
    if (!find_tlv(data, lc, TAG_KEY, &key, &keyLen)) return sw(resp, SW_WRONG_SYNTAX);
    if (keyLen == 0) {  // clear the access key
        g_be->akeyClear();
        return sw(resp, SW_OK);
    }
    // key = [algo][16-byte key]; verify the host's proof over its challenge.
    if (keyLen != 1 + AKEY_LEN) return sw(resp, SW_WRONG_SYNTAX);
    const uint8_t* chal = nullptr; size_t chalLen = 0;
    const uint8_t* resp75 = nullptr; size_t respLen = 0;
    if (!find_tlv(data, lc, TAG_CHALLENGE, &chal, &chalLen) || chalLen != CHALLENGE_LEN ||
        !find_tlv(data, lc, TAG_FULL_RESP, &resp75, &respLen) || respLen != HMAC_SHA1_LEN)
        return sw(resp, SW_WRONG_SYNTAX);
    uint8_t expect[HMAC_SHA1_LEN];
    uint16_t s = SW_OK;
    if (!g_be->hmacSha1(key + 1, AKEY_LEN, chal, CHALLENGE_LEN, expect)) {
        s = SW_GENERIC_ERROR;
    } else if (!ct_equal(expect, resp75, HMAC_SHA1_LEN)) {
        s = SW_NO_SUCH_OBJECT;  // response does not match
    } else if (!first_key_confirmed()) {
        s = SW_NOT_SATISFIED;
    } else if (!g_be->akeySet(key + 1)) {
        s = SW_GENERIC_ERROR;
    }
    wipe(expect, sizeof(expect));
    return sw(resp, s);
}

int cmd_validate(const uint8_t* data, size_t lc, uint8_t* resp, size_t resp_max, uint32_t le) {
    uint8_t akey[AKEY_LEN];
    const oath_akey_t keyState = g_be->akeyGet(akey);
    if (keyState == OATH_AKEY_NONE) return sw(resp, SW_NO_SUCH_OBJECT);  // auth not enabled
    if (keyState != OATH_AKEY_SET) return sw(resp, SW_GENERIC_ERROR);
    if (g_challenge_attempts == 0) {
        wipe(akey, sizeof(akey));
        return sw(resp, SW_NOT_SATISFIED);
    }

    const uint8_t* resp75 = nullptr; size_t respLen = 0;
    const uint8_t* hostChal = nullptr; size_t hostLen = 0;
    uint8_t expect[HMAC_SHA1_LEN];
    uint8_t reply[HMAC_SHA1_LEN];
    uint16_t s = SW_OK;
    if (!find_tlv(data, lc, TAG_FULL_RESP, &resp75, &respLen) || respLen != HMAC_SHA1_LEN ||
        !find_tlv(data, lc, TAG_CHALLENGE, &hostChal, &hostLen) || hostLen != CHALLENGE_LEN) {
        s = SW_WRONG_SYNTAX;
    } else if (!g_be->hmacSha1(akey, AKEY_LEN, g_sel_challenge, CHALLENGE_LEN, expect) ||
               !g_be->hmacSha1(akey, AKEY_LEN, hostChal, CHALLENGE_LEN, reply)) {
        s = SW_GENERIC_ERROR;
    } else if (!ct_equal(expect, resp75, HMAC_SHA1_LEN)) {
        s = SW_WRONG_SYNTAX;
        uint8_t& failures = validate_failures();
        if (failures < MAX_LOCKED_VALIDATE_FAILURES) failures++;
    } else {
        validate_failures() = 0;
    }
    wipe(akey, sizeof(akey));
    wipe(expect, sizeof(expect));
    // A successful VALIDATE reports nothing: the codes it unlocks report
    // through the OATH session.
    if (s != SW_OK) feedback_report_verify(FEEDBACK_SVC_OATH, false, FEEDBACK_REMAINING_UNKNOWN);
    // A success ends the challenge, so a proof is accepted once.
    g_challenge_attempts = s == SW_OK ? 0 : g_challenge_attempts - 1;
    if (g_challenge_attempts == 0) wipe(g_sel_challenge, sizeof(g_sel_challenge));
    if (s != SW_OK) {
        wipe(reply, sizeof(reply));
        return sw(resp, s);
    }

    g_validated = true;
    size_t p = 0;
    put_tlv(&p, TAG_FULL_RESP, reply, sizeof(reply));
    wipe(reply, sizeof(reply));
    return emit(p, le, resp, resp_max);
}

int cmd_reset(const apdu_t* a, uint8_t* resp) {
    if (a->p1 != RESET_P1 || a->p2 != RESET_P2) return sw(resp, SW_WRONG_SYNTAX);
    if (!g_be->confirm(OATH_CONFIRM_RESET, nullptr, nullptr)) return sw(resp, SW_NOT_SATISFIED);
    // The access key guards the credentials a failed erase leaves.
    if (!g_be->wipeAll()) return sw(resp, SW_GENERIC_ERROR);
    g_be->akeyClear();
    g_validated = true;
    g_challenge_attempts = 0;
    return sw(resp, SW_OK);
}

int process_apdu(const uint8_t* cmd, size_t cmd_len, uint8_t* resp, size_t resp_max) {
    if (!g_be || resp_max < 2) return sw(resp, SW_INS_NOT_SUPPORTED);
    apdu_t a;
    if (!apdu_parse(cmd, cmd_len, &a)) return sw(resp, SW_WRONG_LENGTH);

    // Any command other than SEND REMAINING discards an unsent remainder.
    if (a.ins != INS_SEND_REMAINING) clear_build();

    // SELECT-by-AID (routed here by the dispatcher) uses ISO INS 0xA4 with
    // P1=0x04; CALCULATE ALL is also 0xA4 but with P1=0x00.
    if (a.ins == INS_ISO_SELECT && a.p1 == SELECT_BY_AID) {
        return cmd_select(resp, resp_max, a.le);
    }

    switch (a.ins) {
        case INS_RESET:
            return reported(FEEDBACK_OP_RESET, cmd_reset(&a, resp), resp);
        case INS_VALIDATE:
            return cmd_validate(a.data, a.lc, resp, resp_max, a.le);
        default:
            break;
    }

    // Everything else needs a validated session when an access key is set.
    if (!g_validated) return sw(resp, SW_AUTH_REQUIRED);

    switch (a.ins) {
        case INS_PUT:            return cmd_put(a.data, a.lc, resp);
        case INS_DELETE:         return cmd_delete(a.data, a.lc, resp);
        case INS_SET_CODE:       return reported(FEEDBACK_OP_CHANGE_PIN, cmd_set_code(a.data, a.lc, resp), resp);
        case INS_RENAME:         return reported(FEEDBACK_OP_KEY_UPDATE, cmd_rename(a.data, a.lc, resp), resp);
        case INS_LIST:           return cmd_list(resp, resp_max, a.le);
        case INS_CALCULATE:      return reported_code(cmd_calculate(&a, resp, resp_max), resp);
        case INS_CALCULATE_ALL:  return cmd_calculate_all(&a, resp, resp_max);
        case INS_SEND_REMAINING: return cmd_send_remaining(&a, resp, resp_max);
        default:                 return sw(resp, SW_INS_NOT_SUPPORTED);
    }
}

// Commands the badge lock refuses. RESET needs no access key and is always
// refused. With an access key set, VALIDATE guards everything else; without
// one only SELECT, LIST (account names, no secrets) and SEND REMAINING pass.
// After MAX_LOCKED_VALIDATE_FAILURES failed attempts VALIDATE is refused too.
bool refusedWhileLocked(const apdu_t* a) {
    if (a->ins == INS_RESET) return true;
    if (a->ins == INS_VALIDATE && validate_failures() >= MAX_LOCKED_VALIDATE_FAILURES) return true;
    switch (a->ins) {
        case INS_ISO_SELECT:
            if (a->p1 == SELECT_BY_AID) return false;
            break;
        case INS_LIST:
        case INS_SEND_REMAINING:
            return false;
        default:
            break;
    }
    uint8_t akey[AKEY_LEN];
    const bool accessKeySet = g_be->akeyGet(akey) == OATH_AKEY_SET;
    wipe(akey, sizeof(akey));
    return !accessKeySet;
}

void deselect() {
    g_validated = false;
    g_challenge_attempts = 0;
    wipe(g_sel_challenge, sizeof(g_sel_challenge));
    clear_build();
}

} // namespace

extern "C" void oath_set_backend(const oath_backend_t* backend) {
    g_be = backend;
}

extern "C" const scard_applet_t* oath_applet(void) {
    static const uint8_t kAid[7] = {0xA0, 0x00, 0x00, 0x05, 0x27, 0x21, 0x01};
    static const scard_applet_t applet = {
        "oath", kAid, sizeof(kAid), process_apdu, deselect, refusedWhileLocked, FEEDBACK_SVC_OATH,
        INS_SEND_REMAINING,
    };
    return &applet;
}
