/**
 * \file
 * \brief Security Domain applet (see cdc_scard/security_domain.h).
 *
 * Protocol reference: GlobalPlatform Card Specification 2.3.1, Amendment F,
 * and yubikit securitydomain.py.
 */

#include "sd.h"
#include "scp.h"
#include "scp_keys.h"

#include "cdc_core/Crypto.h"
#include "cdc_core/feedback_report.h"
#include "cdc_core/usb_applet_lock.h"
#include "cdc_scard/resp_chain.h"
#include "cdc_scard/tlv.h"

#include <cstring>
#include <esp_attr.h>

namespace cdc::scard::sd {

namespace {

using crypto::P256_POINT_LEN;
using crypto::P256_SCALAR_LEN;
using keys::Attribute;
using keys::Kind;
using keys::Ref;
using keys::Result;

constexpr uint8_t CLA_GP = 0x80;
constexpr uint8_t INS_INITIALIZE_UPDATE = 0x50;
constexpr uint8_t INS_PUT_KEY = 0xD8;
constexpr uint8_t INS_STORE_DATA = 0xE2;
constexpr uint8_t INS_DELETE_KEY = 0xE4;
constexpr uint8_t INS_GENERATE_KEY = 0xF1;

constexpr uint8_t SELECT_BY_DF_NAME = 0x04;
constexpr uint8_t STORE_DATA_P1 = 0x90;     // last block, DGI format of the hosts
constexpr uint8_t PUT_KEY_SET = 0x80;       // P2: several keys in one command
constexpr uint8_t DELETE_LAST = 0x01;

constexpr uint16_t DATA_KEY_INFORMATION = 0x00E0;
constexpr uint16_t DATA_CARD_RECOGNITION = 0x0066;
constexpr uint16_t DATA_CA_KLOC = 0xFF33;   // CAs of host certificates
constexpr uint16_t DATA_CA_KLCC = 0xFF34;   // CAs of the certificates of the badge
constexpr uint16_t DATA_CERTIFICATES = 0xBF21;

constexpr uint16_t TAG_KEY_INFO = 0xC0;
constexpr uint16_t TAG_CONTROL_REFERENCE = 0xA6;
constexpr uint16_t TAG_KEY_REFERENCE = 0x83;
constexpr uint16_t TAG_ISSUER_KIND = 0x80;
constexpr uint16_t TAG_ISSUER_ID = 0x42;
constexpr uint16_t TAG_ALLOWLIST = 0x70;
constexpr uint16_t TAG_SERIAL = 0x93;
constexpr uint16_t TAG_CERTIFICATE = 0x30;
constexpr uint16_t TAG_DELETE_KID = 0xD0;
constexpr uint16_t TAG_DELETE_KVN = 0xD2;
constexpr uint16_t TAG_AES_KEY = 0x88;
constexpr uint16_t TAG_EC_PUBLIC = 0xB0;
constexpr uint16_t TAG_EC_PRIVATE = 0xB1;
constexpr uint16_t TAG_EC_PARAMETERS = 0xF0;
constexpr uint8_t CURVE_P256 = 0x00;
constexpr size_t KCV_LEN = 3;

constexpr uint16_t SW_OK = 0x9000;
constexpr uint16_t SW_STORE_FAILED = 0x6581;
constexpr uint16_t SW_WRONG_LENGTH = 0x6700;
constexpr uint16_t SW_NOT_AUTHENTICATED = 0x6982;
constexpr uint16_t SW_BLOCKED = 0x6983;
constexpr uint16_t SW_NOT_SATISFIED = 0x6985;
constexpr uint16_t SW_WRONG_DATA = 0x6A80;
constexpr uint16_t SW_NO_SPACE = 0x6A84;
constexpr uint16_t SW_WRONG_P1P2 = 0x6A86;
constexpr uint16_t SW_KEY_NOT_FOUND = 0x6A88;
constexpr uint16_t SW_INS_NOT_SUPPORTED = 0x6D00;
constexpr uint16_t SW_CLA_NOT_SUPPORTED = 0x6E00;

/// Failed handshakes that block a key; hosts try up to 65 times.
constexpr uint8_t ATTEMPTS_MAX = 64;

// FCI: AID and the longest command data.
constexpr uint8_t FCI[] = {0x6F, 0x10, 0x84, 0x08, 0xA0, 0x00, 0x00, 0x01, 0x51, 0x00, 0x00, 0x00,
                           0xA5, 0x04, 0x9F, 0x65, 0x01, 0xFF};

// Card recognition data (GPCS H.2): GlobalPlatform 2.3.1, card identification
// scheme, SCP03 with parameter 60, SCP11.
constexpr uint8_t CARD_RECOGNITION[] = {
    0x73, 0x3C,
    0x06, 0x07, 0x2A, 0x86, 0x48, 0x86, 0xFC, 0x6B, 0x01,
    0x60, 0x0C, 0x06, 0x0A, 0x2A, 0x86, 0x48, 0x86, 0xFC, 0x6B, 0x02, 0x02, 0x03, 0x01,
    0x63, 0x09, 0x06, 0x07, 0x2A, 0x86, 0x48, 0x86, 0xFC, 0x6B, 0x03,
    0x64, 0x0B, 0x06, 0x09, 0x2A, 0x86, 0x48, 0x86, 0xFC, 0x6B, 0x04, 0x03, 0x60,
    0x64, 0x0B, 0x06, 0x09, 0x2A, 0x86, 0x48, 0x86, 0xFC, 0x6B, 0x04, 0x11, 0x00};
static_assert(CARD_RECOGNITION[1] == sizeof(CARD_RECOGNITION) - 2);

bool (*s_confirm)(scard_sd_confirm_t what) = nullptr;
bool s_changesConfirmed = false;  ///< The user allowed the host of this channel to change keys.

EXT_RAM_BSS_ATTR uint8_t s_response[keys::CHAIN_MAX];
resp_chain_t s_out = {s_response, 0, 0};

/** \brief Failed handshakes of one key since the applet was selected. */
struct Attempts {
    Ref ref;
    uint8_t failed;
    bool blocked;
};
Attempts s_attempts[keys::MAX];
size_t s_attemptCount = 0;
bool s_resetConfirmed = false;

void forgetAttempts() {
    std::memset(s_attempts, 0, sizeof(s_attempts));
    s_attemptCount = 0;
    s_resetConfirmed = false;
}

int status(uint8_t* resp, uint16_t sw) { return static_cast<int>(apdu_sw(resp, sw)); }

uint16_t storeStatus(Result result) {
    switch (result) {
        case Result::OK: return SW_OK;
        case Result::NOT_FOUND: return SW_KEY_NOT_FOUND;
        case Result::FULL: return SW_NO_SPACE;
        default: return SW_STORE_FAILED;
    }
}

/** \brief Whether the host may change keys now; asks the user once per channel. */
uint16_t authorizeChange() {
    if (!scp::hostAuthenticated()) return SW_NOT_AUTHENTICATED;
    if (!s_changesConfirmed) s_changesConfirmed = s_confirm && s_confirm(SCARD_SD_CHANGE_KEYS);
    return s_changesConfirmed ? SW_OK : SW_NOT_SATISFIED;
}

// Reading ---------------------------------------------------------------------

uint16_t readKeyInformation(TlvWriter* out) {
    Ref all[keys::MAX];
    const size_t count = keys::list(all);
    for (size_t i = 0; i < count; ++i) {
        const Ref ref = all[i];
        switch (keys::kindOf(ref.kid)) {
            case Kind::Scp03:
                for (uint8_t kid = keys::KID_SCP03; kid <= keys::KID_SCP03_LAST; ++kid) {
                    const uint8_t info[] = {kid, ref.kvn, TAG_AES_KEY, SCP_KEY_LEN};
                    out->put(TAG_KEY_INFO, info, sizeof(info));
                }
                break;
            case Kind::Private: {
                const uint8_t info[] = {ref.kid, ref.kvn, TAG_EC_PRIVATE, P256_SCALAR_LEN};
                out->put(TAG_KEY_INFO, info, sizeof(info));
                break;
            }
            case Kind::Authority: {
                const uint8_t info[] = {ref.kid, ref.kvn, TAG_EC_PUBLIC, P256_POINT_LEN};
                out->put(TAG_KEY_INFO, info, sizeof(info));
                break;
            }
            case Kind::None: break;
        }
    }
    return SW_OK;
}

uint16_t readIssuers(Kind kind, TlvWriter* out) {
    Ref all[keys::MAX];
    const size_t count = keys::list(all);
    for (size_t i = 0; i < count; ++i) {
        uint8_t id[keys::ISSUER_MAX];
        size_t len = sizeof(id);
        if (keys::kindOf(all[i].kid) != kind || keys::loadAttribute(all[i], Attribute::Issuer, id, &len) != Result::OK) {
            continue;
        }
        const uint8_t ref[] = {all[i].kid, all[i].kvn};
        out->put(TAG_ISSUER_ID, id, len);
        out->put(TAG_KEY_REFERENCE, ref, sizeof(ref));
    }
    return out->size() > 0 ? SW_OK : SW_KEY_NOT_FOUND;
}

/** \brief Reads the certificates into s_response. */
uint16_t readCertificates(TlvReader in, size_t* len) {
    Tlv control;
    const uint8_t* ref = nullptr;
    if (!in.expect(TAG_CONTROL_REFERENCE, &control) || !in.done()) return SW_WRONG_DATA;
    TlvReader inner(control);
    if (!inner.expect(TAG_KEY_REFERENCE, 2, &ref) || !inner.done()) return SW_WRONG_DATA;
    *len = sizeof(s_response);
    return storeStatus(keys::loadAttribute({ref[0], ref[1]}, Attribute::Chain, s_response, len));
}

int getData(const apdu_t& a, uint8_t* resp, size_t respMax) {
    TlvWriter out(s_response, sizeof(s_response));
    uint16_t sw = SW_OK;
    size_t len = 0;
    switch (a.p1 << 8 | a.p2) {
        case DATA_KEY_INFORMATION: sw = readKeyInformation(&out); break;
        case DATA_CARD_RECOGNITION: out.raw(CARD_RECOGNITION, sizeof(CARD_RECOGNITION)); break;
        case DATA_CA_KLOC: sw = readIssuers(Kind::Authority, &out); break;
        case DATA_CA_KLCC: sw = readIssuers(Kind::Private, &out); break;
        case DATA_CERTIFICATES: sw = readCertificates({a.data, a.lc}, &len); break;
        default: sw = SW_KEY_NOT_FOUND; break;
    }
    if (sw == SW_OK && !out.ok()) sw = SW_STORE_FAILED;
    return sw == SW_OK ? resp_chain_emit(&s_out, len ? len : out.size(), a.le, resp, respMax) : status(resp, sw);
}

// Changing --------------------------------------------------------------------

/** \brief STORE DATA of a CA identifier: A6 { 80 <0 host, 1 badge> 42 <identifier> 83 <key> }. */
uint16_t storeIssuer(TlvReader in) {
    const uint8_t* kind = nullptr;
    const uint8_t* ref = nullptr;
    Tlv id;
    if (!in.expect(TAG_ISSUER_KIND, 1, &kind) || !in.expect(TAG_ISSUER_ID, &id) || id.len == 0 ||
        id.len > keys::ISSUER_MAX || !in.expect(TAG_KEY_REFERENCE, 2, &ref) || !in.done()) {
        return SW_WRONG_DATA;
    }
    const Ref key = {ref[0], ref[1]};
    if (keys::kindOf(key.kid) != (*kind == 0 ? Kind::Authority : Kind::Private) || *kind > 1) return SW_WRONG_DATA;
    if (!keys::exists(key)) return SW_KEY_NOT_FOUND;
    const uint16_t sw = authorizeChange();
    return sw == SW_OK ? storeStatus(keys::storeAttribute(key, Attribute::Issuer, id.value, id.len)) : sw;
}

/** \brief Whether a value consists of elements of one tag. */
bool isListOf(uint16_t tag, const Tlv& value) {
    TlvReader in(value);
    for (Tlv entry; in.next(&entry);) {
        if (entry.tag != tag || entry.len == 0) return false;
    }
    return in.done();
}

/** \brief STORE DATA: a CA identifier, or A6 { 83 <key> } with BF21 { certificates } or 70 { serial numbers }. */
uint16_t storeData(const apdu_t& a) {
    if (a.p1 != STORE_DATA_P1 || a.p2 != 0) return SW_WRONG_P1P2;
    TlvReader in(a.data, a.lc);
    Tlv control;
    if (!in.expect(TAG_CONTROL_REFERENCE, &control)) return SW_WRONG_DATA;
    if (in.done()) return storeIssuer(TlvReader(control));

    TlvReader inner(control);
    const uint8_t* ref = nullptr;
    Tlv value;
    if (!inner.expect(TAG_KEY_REFERENCE, 2, &ref) || !inner.done() || !in.next(&value) || !in.done()) return SW_WRONG_DATA;
    const Ref key = {ref[0], ref[1]};
    const Kind kind = keys::kindOf(key.kid);
    Attribute which;
    size_t max = 0;
    if (value.tag == DATA_CERTIFICATES && kind == Kind::Private && isListOf(TAG_CERTIFICATE, value)) {
        which = Attribute::Chain;
        max = keys::CHAIN_MAX;
    } else if (value.tag == TAG_ALLOWLIST && kind == Kind::Authority && isListOf(TAG_SERIAL, value)) {
        which = Attribute::Allowlist;
        max = keys::ALLOWLIST_MAX;
    } else {
        return SW_WRONG_DATA;
    }
    if (value.len > max) return SW_NO_SPACE;
    if (!keys::exists(key)) return SW_KEY_NOT_FOUND;
    const uint16_t sw = authorizeChange();
    return sw == SW_OK ? storeStatus(keys::storeAttribute(key, which, value.value, value.len)) : sw;
}

/** \brief DELETE KEY by KID, KVN or both. The last key stays: only the reset replaces it. */
uint16_t deleteKeys(const apdu_t& a) {
    if (a.p1 != 0 || a.p2 > DELETE_LAST) return SW_WRONG_P1P2;
    uint8_t kid = 0;
    uint8_t kvn = 0;
    TlvReader in(a.data, a.lc);
    for (Tlv part; in.next(&part);) {
        uint8_t* field = part.tag == TAG_DELETE_KID ? &kid : part.tag == TAG_DELETE_KVN ? &kvn : nullptr;
        if (!field || part.len != 1 || *field != 0 || part.value[0] == 0) return SW_WRONG_DATA;
        *field = part.value[0];
    }
    // A key set goes as a whole, named by its KVN.
    if (!in.done() || (kid == 0 && kvn == 0) || (kid != 0 && kid <= keys::KID_SCP03_LAST)) return SW_WRONG_DATA;

    Ref all[keys::MAX];
    const size_t count = keys::list(all);
    const auto matches = [kid, kvn](Ref ref) { return (kid == 0 || ref.kid == kid) && (kvn == 0 || ref.kvn == kvn); };
    size_t matching = 0;
    for (size_t i = 0; i < count; ++i) matching += matches(all[i]);
    if (matching == 0) return SW_KEY_NOT_FOUND;
    if (matching == count) return SW_NOT_SATISFIED;
    uint16_t sw = authorizeChange();
    for (size_t i = 0; i < count && sw == SW_OK; ++i) {
        if (matches(all[i])) sw = storeStatus(keys::remove(all[i]));
    }
    return sw;
}

/**
 * \brief Checks where a new key goes.
 * \param replace KVN of the key of the same KID it replaces, 0 for an additional one.
 */
uint16_t checkTarget(Ref ref, uint8_t replace) {
    if (ref.kvn == 0 || ref.kvn > keys::KVN_MAX) return SW_WRONG_DATA;
    if (replace != 0 && !keys::exists({ref.kid, replace})) return SW_KEY_NOT_FOUND;
    return ref.kvn != replace && keys::exists(ref) ? SW_WRONG_DATA : SW_OK;
}

/** \brief Removes what the new key \p ref replaces: the named key, and for a key set the public one. */
uint16_t finishReplacement(Ref ref, uint8_t replace) {
    Result result = Result::OK;
    if (replace != 0 && replace != ref.kvn) result = keys::remove({ref.kid, replace});
    if (result == Result::OK && ref.kid == keys::KID_SCP03 && replace != keys::KVN_FACTORY) {
        result = keys::remove({keys::KID_SCP03, keys::KVN_FACTORY});
        if (result == Result::NOT_FOUND) result = Result::OK;
    }
    return storeStatus(result);
}

bool decryptKey(const uint8_t* in, size_t len, uint8_t* out) {
    static constexpr uint8_t ZERO_IV[crypto::AES_BLOCK_LEN] = {};
    return crypto::aesCbcDecrypt(scp::dataKey(), SCP_KEY_LEN, ZERO_IV, in, len, out);
}

/** \brief PUT KEY of a key set: KVN, then three times 88 { encrypted key } and a key check value. */
uint16_t putKeySet(uint8_t replace, const uint8_t* data, size_t len, TlvWriter* out) {
    constexpr size_t ENTRY_LEN = 2 + SCP_KEY_LEN + 1 + KCV_LEN;
    const Ref ref = {keys::KID_SCP03, len > 0 ? data[0] : uint8_t{0}};
    if (len != 1 + 3 * ENTRY_LEN) return SW_WRONG_DATA;
    uint16_t sw = checkTarget(ref, replace);
    if (sw != SW_OK) return sw;
    out->raw(&ref.kvn, 1);

    keys::StaticKeys set;
    uint8_t* const parts[] = {set.enc, set.mac, set.dek};
    for (size_t i = 0; i < 3 && sw == SW_OK; ++i) {
        static constexpr uint8_t ONES[crypto::AES_BLOCK_LEN] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
        const uint8_t* entry = data + 1 + i * ENTRY_LEN;
        const uint8_t* kcv = entry + ENTRY_LEN - KCV_LEN;
        uint8_t check[crypto::AES_BLOCK_LEN];
        if (entry[0] != TAG_AES_KEY || entry[1] != SCP_KEY_LEN || kcv[-1] != KCV_LEN ||
            !decryptKey(entry + 2, SCP_KEY_LEN, parts[i]) || !crypto::aesEncryptBlock(parts[i], SCP_KEY_LEN, ONES, check) ||
            !crypto::equalConstTime(check, kcv, KCV_LEN)) {
            sw = SW_WRONG_DATA;
        }
        out->raw(check, KCV_LEN);
    }
    if (sw == SW_OK) sw = authorizeChange();
    if (sw == SW_OK) sw = storeStatus(keys::storeStatic(ref.kvn, set));
    crypto::wipe(&set, sizeof(set));
    return sw == SW_OK ? finishReplacement(ref, replace) : sw;
}

/** \brief PUT KEY of a P-256 key: KVN, B1 { encrypted scalar } or B0 { point }, F0 { curve }, 00 (no check value). */
uint16_t putEcKey(uint8_t replace, uint8_t kid, const uint8_t* data, size_t len, TlvWriter* out) {
    const bool isPrivate = keys::kindOf(kid) == Kind::Private;
    if (len < 2 || data[len - 1] != 0) return SW_WRONG_DATA;
    const Ref ref = {kid, data[0]};
    TlvReader in(data + 1, len - 2);
    const uint8_t* value = nullptr;
    const uint8_t* curve = nullptr;
    if (!in.expect(isPrivate ? TAG_EC_PRIVATE : TAG_EC_PUBLIC, isPrivate ? P256_SCALAR_LEN : P256_POINT_LEN, &value) ||
        !in.expect(TAG_EC_PARAMETERS, 1, &curve) || !in.done() || *curve != CURVE_P256) {
        return SW_WRONG_DATA;
    }
    uint16_t sw = checkTarget(ref, replace);
    if (sw != SW_OK) return sw;
    keys::PrivateKey key;
    const bool valid = isPrivate ? decryptKey(value, P256_SCALAR_LEN, key.scalar) && crypto::p256PublicKey(key.scalar, key.point)
                                 : crypto::p256ValidPoint(value);
    sw = valid ? authorizeChange() : SW_WRONG_DATA;
    if (sw == SW_OK) sw = storeStatus(isPrivate ? keys::storePrivate(ref, key) : keys::storeAuthority(ref, value));
    crypto::wipe(&key, sizeof(key));
    if (sw != SW_OK) return sw;
    out->raw(&ref.kvn, 1);
    return finishReplacement(ref, replace);
}

uint16_t putKey(const apdu_t& a, TlvWriter* out) {
    if (!scp::hostAuthenticated()) return SW_NOT_AUTHENTICATED;
    if (a.p2 == (PUT_KEY_SET | keys::KID_SCP03)) return putKeySet(a.p1, a.data, a.lc, out);
    const Kind kind = keys::kindOf(a.p2);
    return kind == Kind::Private || kind == Kind::Authority ? putEcKey(a.p1, a.p2, a.data, a.lc, out) : SW_WRONG_P1P2;
}

/** \brief GENERATE KEY: KVN, F0 { curve }; answers B0 { point }. */
uint16_t generateKey(const apdu_t& a, TlvWriter* out) {
    if (!scp::hostAuthenticated()) return SW_NOT_AUTHENTICATED;
    if (keys::kindOf(a.p2) != Kind::Private) return SW_WRONG_P1P2;
    if (a.lc < 1) return SW_WRONG_DATA;
    const Ref ref = {a.p2, a.data[0]};
    TlvReader in(a.data + 1, a.lc - 1);
    const uint8_t* curve = nullptr;
    if (!in.expect(TAG_EC_PARAMETERS, 1, &curve) || !in.done() || *curve != CURVE_P256) return SW_WRONG_DATA;
    uint16_t sw = checkTarget(ref, a.p1);
    if (sw == SW_OK) sw = authorizeChange();
    if (sw != SW_OK) return sw;
    keys::PrivateKey key;
    sw = crypto::p256Generate(scpRandom, key.scalar, key.point) ? storeStatus(keys::storePrivate(ref, key)) : SW_STORE_FAILED;
    if (sw == SW_OK) out->put(TAG_EC_PUBLIC, key.point, sizeof(key.point));
    crypto::wipe(&key, sizeof(key));
    return sw == SW_OK ? finishReplacement(ref, a.p1) : sw;
}

/** \brief Runs a command that changes keys and reports it to the user. */
int change(const apdu_t& a, uint8_t* resp, size_t respMax) {
    TlvWriter out(s_response, sizeof(s_response));
    uint16_t sw = SW_NOT_AUTHENTICATED;
    feedback_op_t op = FEEDBACK_OP_SETTINGS;
    switch (a.ins) {
        case INS_PUT_KEY: op = FEEDBACK_OP_KEY_IMPORT; sw = putKey(a, &out); break;
        case INS_GENERATE_KEY: op = FEEDBACK_OP_KEY_CREATE; sw = generateKey(a, &out); break;
        case INS_DELETE_KEY:
            op = FEEDBACK_OP_KEY_DELETE;
            if (scp::hostAuthenticated()) sw = deleteKeys(a);
            break;
        default:
            if (scp::hostAuthenticated()) sw = storeData(a);
            break;
    }
    if (sw != SW_NOT_AUTHENTICATED) {
        feedback_report(FEEDBACK_SVC_USB, op, sw == SW_OK ? FEEDBACK_OK : FEEDBACK_FAILED);
    }
    return sw == SW_OK ? resp_chain_emit(&s_out, out.size(), a.le, resp, respMax) : status(resp, sw);
}

// Dispatch --------------------------------------------------------------------

int processApdu(const uint8_t* cmd, size_t cmdLen, uint8_t* resp, size_t respMax) {
    apdu_t a;
    if (!apdu_parse(cmd, cmdLen, &a)) return status(resp, SW_WRONG_LENGTH);
    if (a.cla == CLA_ISO7816 && a.ins == INS_GET_RESPONSE) return resp_chain_get_response(&s_out, &a, resp, respMax);
    resp_chain_clear(&s_out);
    if (a.cla != CLA_ISO7816 && a.cla != CLA_GP) return status(resp, SW_CLA_NOT_SUPPORTED);
    if (a.ins == INS_SELECT) {
        if (a.p1 != SELECT_BY_DF_NAME) return status(resp, SW_WRONG_P1P2);
        forgetAttempts();
        s_changesConfirmed = false;
        return static_cast<int>(apdu_build_response(resp, respMax, FCI, sizeof(FCI), SW_OK));
    }
    switch (a.ins) {
        case INS_GET_DATA: return keys::ready() ? getData(a, resp, respMax) : status(resp, SW_NOT_SATISFIED);
        case INS_PUT_KEY:
        case INS_GENERATE_KEY:
        case INS_DELETE_KEY:
        case INS_STORE_DATA: return change(a, resp, respMax);
        default: return status(resp, SW_INS_NOT_SUPPORTED);
    }
}

void deselect() {
    resp_chain_clear(&s_out);
    forgetAttempts();
    s_changesConfirmed = false;
}

bool refusedWhileLocked(const apdu_t* a) {
    return a->ins == INS_PUT_KEY || a->ins == INS_GENERATE_KEY || a->ins == INS_DELETE_KEY || a->ins == INS_STORE_DATA;
}

/** \brief The entry of the key a handshake command names; null when there is no such key. */
Attempts* attemptsFor(const apdu_t& a) {
    if (s_attemptCount == 0) {
        Ref all[keys::MAX];
        s_attemptCount = keys::list(all);
        for (size_t i = 0; i < s_attemptCount; ++i) s_attempts[i].ref = all[i];
    }
    const bool keySet = a.ins == INS_INITIALIZE_UPDATE;
    const Ref ref = {keySet ? keys::KID_SCP03 : static_cast<uint8_t>(a.p2 & 0x7F), a.p1};
    Attempts* found = nullptr;
    for (size_t i = 0; i < s_attemptCount; ++i) {
        Attempts& entry = s_attempts[i];
        // KVN 0 names the first key set, during a reset the first one that is not blocked.
        if (keySet && ref.kvn == 0 && entry.ref.kid == ref.kid) {
            if (!found || found->blocked) found = &entry;
        } else if (entry.ref == ref) {
            found = &entry;
        }
    }
    return found;
}

/** \brief A key reached the limit: asks once for the reset, blocks the key, and resets with the last one. */
uint16_t blockKey(Attempts* entry) {
    if (!s_resetConfirmed) s_resetConfirmed = !usb_applets_locked() && s_confirm && s_confirm(SCARD_SD_RESET);
    if (!s_resetConfirmed) {
        forgetAttempts();
        return SW_NOT_SATISFIED;
    }
    entry->blocked = true;
    for (size_t i = 0; i < s_attemptCount; ++i) {
        if (!s_attempts[i].blocked) return SW_BLOCKED;
    }
    const bool ok = keys::reset();
    forgetAttempts();
    feedback_report(FEEDBACK_SVC_USB, FEEDBACK_OP_RESET, ok ? FEEDBACK_OK : FEEDBACK_FAILED);
    return ok ? SW_BLOCKED : SW_STORE_FAILED;
}

}  // namespace

int handshake(const apdu_t& a, uint8_t* resp, size_t respMax) {
    Attempts* entry = (a.cla & CLA_CHAIN) == 0 && a.cla == CLA_GP && keys::ready() ? attemptsFor(a) : nullptr;
    if (entry && entry->blocked) {
        scp::end();
        return status(resp, SW_BLOCKED);
    }
    s_changesConfirmed = false;
    const int n = scp::handshake(a, resp, respMax);
    if (scp::open()) {
        forgetAttempts();
        return n;
    }
    // INITIALIZE UPDATE counts until the host completes the handshake.
    const bool failed = a.ins == INS_INITIALIZE_UPDATE || resp[n - 2] != SW_OK >> 8;
    if (!entry || !failed || ++entry->failed < ATTEMPTS_MAX) return n;
    scp::end();
    crypto::wipe(resp, static_cast<size_t>(n));
    return status(resp, blockKey(entry));
}

}  // namespace cdc::scard::sd

extern "C" void scard_sd_init(bool (*confirm)(scard_sd_confirm_t what)) { cdc::scard::sd::s_confirm = confirm; }

extern "C" const scard_applet_t* scard_sd_applet(void) {
    using namespace cdc::scard::sd;
    static const uint8_t kAid[] = {0xA0, 0x00, 0x00, 0x01, 0x51, 0x00, 0x00, 0x00};
    static const scard_applet_t applet = {
        "sd", kAid, sizeof(kAid), processApdu, deselect, refusedWhileLocked, FEEDBACK_SVC_USB, 0,
    };
    return &applet;
}
