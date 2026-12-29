/**
 * \file
 * \brief YubiHSM Auth command set (see HsmAuthApplet.h).
 *
 * Protocol reference: yubikit hsmauth.py; session keys of an asymmetric
 * credential: AsymmetricAuth of python-yubihsm.
 */

#include "HsmAuthApplet.h"

#include "cdc_core/Crypto.h"
#include "cdc_core/KeyStore.h"
#include "cdc_core/feedback_report.h"
#include "cdc_core/usb_applet_lock.h"
#include "cdc_log.h"
#include "cdc_scard/apdu.h"
#include "cdc_scard/mgmt.h"
#include "cdc_scard/resp_chain.h"
#include "cdc_scard/scp_crypto.h"
#include "cdc_scard/tlv.h"

#include <cstdio>
#include <cstring>
#include <esp_attr.h>

namespace cdc::mod_hsmauth {
namespace {

using core::KeyStore;
using crypto::P256_POINT_LEN;
using crypto::P256_SCALAR_LEN;
using scard::SCP_CONTEXT_LEN;
using scard::SCP_KEY_LEN;
using scard::Tlv;
using scard::TlvReader;
using scard::TlvWriter;

const char* const TAG = "HSMAUTH";

constexpr uint8_t INS_PUT = 0x01;
constexpr uint8_t INS_DELETE = 0x02;
constexpr uint8_t INS_CALCULATE = 0x03;
constexpr uint8_t INS_GET_HOST_CHALLENGE = 0x04;
constexpr uint8_t INS_LIST = 0x05;
constexpr uint8_t INS_RESET = 0x06;
constexpr uint8_t INS_VERSION = 0x07;
constexpr uint8_t INS_PUT_MANAGEMENT_KEY = 0x08;
constexpr uint8_t INS_GET_MANAGEMENT_RETRIES = 0x09;
constexpr uint8_t INS_GET_PUBLIC_KEY = 0x0A;
constexpr uint8_t INS_CHANGE_PASSWORD = 0x0B;

constexpr uint8_t SELECT_BY_DF_NAME = 0x04;
constexpr uint8_t RESET_P1 = 0xDE;
constexpr uint8_t RESET_P2 = 0xAD;
constexpr uint8_t P1_WITH_PASSWORD = 0;
constexpr uint8_t P1_WITH_MANAGEMENT_KEY = 1;

constexpr uint16_t TAG_LABEL = 0x71;
constexpr uint16_t TAG_LABEL_LIST = 0x72;
constexpr uint16_t TAG_PASSWORD = 0x73;
constexpr uint16_t TAG_ALGORITHM = 0x74;
constexpr uint16_t TAG_KEY_ENC = 0x75;
constexpr uint16_t TAG_KEY_MAC = 0x76;
constexpr uint16_t TAG_CONTEXT = 0x77;
constexpr uint16_t TAG_RESPONSE = 0x78;
constexpr uint16_t TAG_VERSION = 0x79;
constexpr uint16_t TAG_TOUCH = 0x7A;
constexpr uint16_t TAG_MANAGEMENT_KEY = 0x7B;
constexpr uint16_t TAG_PUBLIC_KEY = 0x7C;
constexpr uint16_t TAG_PRIVATE_KEY = 0x7D;

constexpr uint16_t SW_OK = 0x9000;
constexpr uint16_t SW_RETRIES = 0x63C0;  // low nibble: attempts left
constexpr uint16_t SW_STORE_FAILED = 0x6581;
constexpr uint16_t SW_WRONG_LENGTH = 0x6700;
constexpr uint16_t SW_NOT_TOUCHED = 0x6982;
constexpr uint16_t SW_LABEL_EXISTS = 0x6983;
constexpr uint16_t SW_NOT_ASYMMETRIC = 0x6983;
constexpr uint16_t SW_NOT_SATISFIED = 0x6985;
constexpr uint16_t SW_WRONG_DATA = 0x6A80;
constexpr uint16_t SW_NOT_FOUND = 0x6A82;
constexpr uint16_t SW_NO_SPACE = 0x6A84;
constexpr uint16_t SW_WRONG_P1P2 = 0x6A86;
constexpr uint16_t SW_INS_NOT_SUPPORTED = 0x6D00;
constexpr uint16_t SW_CLA_NOT_SUPPORTED = 0x6E00;

constexpr uint8_t ALG_AES128 = 38;
constexpr uint8_t ALG_P256 = 39;
constexpr uint8_t RETRIES = 8;
constexpr size_t PASSWORD_LEN = 16;
constexpr size_t MANAGEMENT_KEY_LEN = 16;
constexpr size_t KEY_LEN = 2 * SCP_KEY_LEN;  // K-ENC and K-MAC, or the P-256 scalar
static_assert(KEY_LEN == P256_SCALAR_LEN);
constexpr size_t SESSION_KEYS_LEN = sizeof(scard::ScpSessionKeys);
constexpr size_t RECEIPT_LEN = crypto::AES_BLOCK_LEN;

// Key store records. A credential is named after the hash of its label:
// type = algorithm, public part = attempts left, touch flag, label length,
// label and, for P-256, the public point; secret = password and key.
constexpr const char* STORE_NS = "hsm";
constexpr const char* STORE_MANAGEMENT = "mgmt";  // public part: attempts left
constexpr char NAME_PREFIX = 'c';
constexpr size_t NAME_HASH_LEN = (NVS_KEY_NAME_MAX_SIZE - 2) / 2;
constexpr size_t PUB_HEADER_LEN = 3;
constexpr size_t PUB_MAX = PUB_HEADER_LEN + LABEL_MAX + P256_POINT_LEN;

constexpr uint8_t FACTORY_MANAGEMENT_KEY[MANAGEMENT_KEY_LEN] = {};

struct Credential {
    char name[NVS_KEY_NAME_MAX_SIZE] = {};
    uint8_t algorithm = 0;
    uint8_t retries = 0;
    bool touch = false;
    uint8_t labelLen = 0;
    char label[LABEL_MAX + 1] = {};
    uint8_t point[P256_POINT_LEN] = {};
    struct {
        uint8_t password[PASSWORD_LEN];
        uint8_t key[KEY_LEN];
    } secret = {};

    Credential() = default;
    Credential(const Credential&) = delete;
    Credential& operator=(const Credential&) = delete;
    ~Credential() { crypto::wipe(&secret, sizeof(secret)); }
};

ConfirmFn g_confirm = nullptr;

// Longest command data: CALCULATE with an asymmetric credential.
constexpr size_t COMMAND_MAX = 512;
EXT_RAM_BSS_ATTR uint8_t g_chain[COMMAND_MAX];
size_t g_chainLen = 0;
bool g_chainOpen = false;
uint8_t g_chainHeader[3];  // INS, P1, P2

constexpr size_t LIST_ENTRY_MAX = 2 + 1 + 1 + LABEL_MAX + 1;
EXT_RAM_BSS_ATTR uint8_t g_response[CREDENTIALS_MAX * LIST_ENTRY_MAX];
resp_chain_t g_out = {g_response, 0, 0};
EXT_RAM_BSS_ATTR char g_names[CREDENTIALS_MAX + 1][NVS_KEY_NAME_MAX_SIZE];

// Ephemeral key of the last GET CHALLENGE for a P-256 credential, for one CALCULATE.
struct {
    bool valid;
    char name[NVS_KEY_NAME_MAX_SIZE];
    uint8_t scalar[P256_SCALAR_LEN];
    uint8_t point[P256_POINT_LEN];
} g_ephemeral;

void resetChain() {
    crypto::wipe(g_chain, g_chainLen);
    g_chainLen = 0;
    g_chainOpen = false;
}

void endSession() {
    resetChain();
    resp_chain_clear(&g_out);
    crypto::wipe(&g_ephemeral, sizeof(g_ephemeral));
}

uint16_t storeStatus(KeyStore::Result result) {
    switch (result) {
        case KeyStore::Result::OK: return SW_OK;
        case KeyStore::Result::NOT_FOUND: return SW_NOT_FOUND;
        case KeyStore::Result::FULL: return SW_NO_SPACE;
        default:
            LOG_E(TAG, "Key store error %u", static_cast<unsigned>(result));
            return SW_STORE_FAILED;
    }
}

uint16_t retriesStatus(uint8_t left) { return static_cast<uint16_t>(SW_RETRIES | left); }

// Credentials -----------------------------------------------------------------

/** \brief Sets label and record name. `false` for a label that is none. */
bool setLabel(const Tlv& tlv, Credential* c) {
    if (tlv.len == 0 || tlv.len > LABEL_MAX || std::memchr(tlv.value, 0, tlv.len)) return false;
    uint8_t hash[crypto::SHA256_LEN];
    if (!crypto::sha256(tlv.value, tlv.len, hash)) return false;
    std::memcpy(c->label, tlv.value, tlv.len);
    c->label[tlv.len] = '\0';
    c->labelLen = static_cast<uint8_t>(tlv.len);
    c->name[0] = NAME_PREFIX;
    for (size_t i = 0; i < NAME_HASH_LEN; ++i) snprintf(c->name + 1 + 2 * i, 3, "%02x", hash[i]);
    return true;
}

uint16_t save(const Credential& c) {
    uint8_t pub[PUB_MAX];
    TlvWriter w(pub, sizeof(pub));
    const uint8_t header[PUB_HEADER_LEN] = {c.retries, static_cast<uint8_t>(c.touch), c.labelLen};
    w.raw(header, sizeof(header));
    w.raw(c.label, c.labelLen);
    if (c.algorithm == ALG_P256) w.raw(c.point, sizeof(c.point));
    return storeStatus(KeyStore::instance().put(STORE_NS, c.name, c.algorithm, pub, w.size(),
                                                reinterpret_cast<const uint8_t*>(&c.secret), sizeof(c.secret)));
}

/** \brief Loads the record c->name. A credential without attempts left is erased and not found. */
uint16_t load(Credential* c) {
    uint8_t pub[PUB_MAX];
    size_t pubLen = sizeof(pub);
    size_t secretLen = sizeof(c->secret);
    const uint16_t sw = storeStatus(KeyStore::instance().get(STORE_NS, c->name, &c->algorithm, pub, &pubLen,
                                                             reinterpret_cast<uint8_t*>(&c->secret), &secretLen));
    if (sw != SW_OK) return sw;
    const size_t pointLen = c->algorithm == ALG_P256 ? P256_POINT_LEN : 0;
    if (secretLen != sizeof(c->secret) || pubLen < PUB_HEADER_LEN || pub[2] > LABEL_MAX ||
        pubLen != PUB_HEADER_LEN + pub[2] + pointLen) {
        return SW_STORE_FAILED;
    }
    c->retries = pub[0];
    c->touch = pub[1] != 0;
    c->labelLen = pub[2];
    std::memcpy(c->label, pub + PUB_HEADER_LEN, c->labelLen);
    c->label[c->labelLen] = '\0';
    std::memcpy(c->point, pub + PUB_HEADER_LEN + c->labelLen, pointLen);
    if (c->retries == 0) {
        (void)KeyStore::instance().erase(STORE_NS, c->name);
        return SW_NOT_FOUND;
    }
    return SW_OK;
}

uint16_t find(const Tlv& label, Credential* c) { return setLabel(label, c) ? load(c) : SW_WRONG_DATA; }

/** \brief Reports a wrong secret with the attempts left and returns its status word. */
uint16_t wrongSecret(uint8_t left) {
    feedback_report_verify(FEEDBACK_SVC_HSMAUTH, false, left);
    return retriesStatus(left);
}

/**
 * \brief Whether the last attempt is kept back: on the locked badge a host
 *        must not delete a credential or block the management key by guessing.
 */
bool lastAttemptHeld(uint8_t retries) { return retries == 1 && usb_applets_locked(); }

/** \brief Checks the password of a loaded credential; deletes the credential after the last attempt. */
uint16_t checkPassword(Credential* c, const uint8_t* password) {
    if (lastAttemptHeld(c->retries)) return SW_NOT_SATISFIED;
    --c->retries;
    const uint16_t counted = save(*c);
    if (counted != SW_OK) return counted;
    if (crypto::equalConstTime(c->secret.password, password, PASSWORD_LEN)) {
        c->retries = RETRIES;
        return save(*c);
    }
    if (c->retries == 0) {
        (void)KeyStore::instance().erase(STORE_NS, c->name);
        feedback_report(FEEDBACK_SVC_HSMAUTH, FEEDBACK_OP_KEY_DELETE, FEEDBACK_OK);
    }
    return wrongSecret(c->retries);
}

// Management key --------------------------------------------------------------

uint16_t saveManagementKey(const uint8_t* key, uint8_t retries) {
    return storeStatus(
        KeyStore::instance().put(STORE_NS, STORE_MANAGEMENT, 0, &retries, 1, key, MANAGEMENT_KEY_LEN));
}

/** \brief Reads the management key; the factory key while none is stored. */
KeyStore::Result loadManagementKey(uint8_t key[MANAGEMENT_KEY_LEN], uint8_t* retries) {
    uint8_t type = 0;
    size_t pubLen = 1;
    size_t keyLen = MANAGEMENT_KEY_LEN;
    KeyStore::Result result =
        KeyStore::instance().get(STORE_NS, STORE_MANAGEMENT, &type, retries, &pubLen, key, &keyLen);
    if (result == KeyStore::Result::NOT_FOUND) {
        std::memcpy(key, FACTORY_MANAGEMENT_KEY, MANAGEMENT_KEY_LEN);
        *retries = RETRIES;
        return KeyStore::Result::OK;
    }
    if (result == KeyStore::Result::OK && (pubLen != 1 || keyLen != MANAGEMENT_KEY_LEN)) result = KeyStore::Result::DAMAGED;
    return result;
}

uint16_t checkManagementKey(const uint8_t* given) {
    uint8_t key[MANAGEMENT_KEY_LEN];
    uint8_t retries = 0;
    uint16_t sw = storeStatus(loadManagementKey(key, &retries));
    if (sw == SW_OK && retries == 0) sw = wrongSecret(0);
    if (sw == SW_OK && lastAttemptHeld(retries)) sw = SW_NOT_SATISFIED;
    if (sw == SW_OK) sw = saveManagementKey(key, --retries);
    if (sw == SW_OK) {
        sw = crypto::equalConstTime(key, given, sizeof(key)) ? saveManagementKey(key, RETRIES) : wrongSecret(retries);
    }
    crypto::wipe(key, sizeof(key));
    return sw;
}

bool managementKeyIsPublic() {
    uint8_t key[MANAGEMENT_KEY_LEN];
    uint8_t retries = 0;
    const bool known = loadManagementKey(key, &retries) == KeyStore::Result::OK;
    const bool isPublic = !known || crypto::equalConstTime(key, FACTORY_MANAGEMENT_KEY, sizeof(key));
    crypto::wipe(key, sizeof(key));
    return isPublic;
}

// Commands --------------------------------------------------------------------

uint16_t cmdPut(TlvReader in) {
    const uint8_t* management = nullptr;
    const uint8_t* algorithm = nullptr;
    const uint8_t* password = nullptr;
    const uint8_t* touch = nullptr;
    Tlv label;
    if (!in.expect(TAG_MANAGEMENT_KEY, MANAGEMENT_KEY_LEN, &management) || !in.expect(TAG_LABEL, &label) ||
        !in.expect(TAG_ALGORITHM, 1, &algorithm)) {
        return SW_WRONG_DATA;
    }
    Credential c;
    c.algorithm = *algorithm;
    bool generate = false;
    if (c.algorithm == ALG_AES128) {
        const uint8_t* enc = nullptr;
        const uint8_t* mac = nullptr;
        if (!in.expect(TAG_KEY_ENC, SCP_KEY_LEN, &enc) || !in.expect(TAG_KEY_MAC, SCP_KEY_LEN, &mac)) return SW_WRONG_DATA;
        std::memcpy(c.secret.key, enc, SCP_KEY_LEN);
        std::memcpy(c.secret.key + SCP_KEY_LEN, mac, SCP_KEY_LEN);
    } else if (c.algorithm == ALG_P256) {
        Tlv key;
        if (!in.expect(TAG_PRIVATE_KEY, &key) || (key.len != 0 && key.len != P256_SCALAR_LEN)) return SW_WRONG_DATA;
        generate = key.len == 0;
        std::memcpy(c.secret.key, key.value, key.len);
    } else {
        return SW_WRONG_DATA;
    }
    if (!in.expect(TAG_PASSWORD, PASSWORD_LEN, &password) || !in.expect(TAG_TOUCH, 1, &touch) || !in.done() ||
        *touch > 1 || !setLabel(label, &c)) {
        return SW_WRONG_DATA;
    }
    std::memcpy(c.secret.password, password, PASSWORD_LEN);
    c.touch = *touch != 0;
    c.retries = RETRIES;

    uint16_t sw = checkManagementKey(management);
    if (sw != SW_OK) return sw;
    {
        Credential existing;
        std::memcpy(existing.name, c.name, sizeof(c.name));
        sw = load(&existing);
    }
    if (sw == SW_OK) return SW_LABEL_EXISTS;
    if (sw != SW_NOT_FOUND) return sw;
    size_t count = 0;
    const size_t records = KeyStore::instance().list(STORE_NS, g_names, CREDENTIALS_MAX + 1);
    for (size_t i = 0; i < records; ++i) count += g_names[i][0] == NAME_PREFIX;
    if (count >= CREDENTIALS_MAX) return SW_NO_SPACE;

    if (generate) {
        if (!crypto::p256Generate(scard::scpRandom, c.secret.key, c.point)) return SW_STORE_FAILED;
    } else if (c.algorithm == ALG_P256 && !crypto::p256PublicKey(c.secret.key, c.point)) {
        return SW_WRONG_DATA;
    }
    return save(c);
}

uint16_t cmdDelete(TlvReader in) {
    const uint8_t* management = nullptr;
    Tlv label;
    Credential c;
    if (!in.expect(TAG_MANAGEMENT_KEY, MANAGEMENT_KEY_LEN, &management) || !in.expect(TAG_LABEL, &label) ||
        !in.done() || !setLabel(label, &c)) {
        return SW_WRONG_DATA;
    }
    const uint16_t sw = checkManagementKey(management);
    return sw == SW_OK ? storeStatus(KeyStore::instance().erase(STORE_NS, c.name)) : sw;
}

uint16_t cmdPutManagementKey(TlvReader in) {
    const uint8_t* current = nullptr;
    const uint8_t* next = nullptr;
    if (!in.expect(TAG_MANAGEMENT_KEY, MANAGEMENT_KEY_LEN, &current) ||
        !in.expect(TAG_MANAGEMENT_KEY, MANAGEMENT_KEY_LEN, &next) || !in.done()) {
        return SW_WRONG_DATA;
    }
    const uint16_t sw = checkManagementKey(current);
    return sw == SW_OK ? saveManagementKey(next, RETRIES) : sw;
}

uint16_t cmdChangePassword(uint8_t p1, TlvReader in) {
    const bool admin = p1 == P1_WITH_MANAGEMENT_KEY;
    Tlv label;
    const uint8_t* current = nullptr;
    const uint8_t* next = nullptr;
    if (!in.expect(TAG_LABEL, &label) ||
        !in.expect(admin ? TAG_MANAGEMENT_KEY : TAG_PASSWORD, admin ? MANAGEMENT_KEY_LEN : PASSWORD_LEN, &current) ||
        !in.expect(TAG_PASSWORD, PASSWORD_LEN, &next) || !in.done()) {
        return SW_WRONG_DATA;
    }
    if (admin) {
        // The factory key is public: whoever holds it must not take over a credential.
        if (managementKeyIsPublic()) return SW_NOT_SATISFIED;
        const uint16_t sw = checkManagementKey(current);
        if (sw != SW_OK) return sw;
    }
    Credential c;
    uint16_t sw = find(label, &c);
    if (sw == SW_OK && !admin) sw = checkPassword(&c, current);
    if (sw != SW_OK) return sw;
    std::memcpy(c.secret.password, next, PASSWORD_LEN);
    c.retries = RETRIES;
    return save(c);
}

uint16_t cmdReset() {
    if (!g_confirm || !g_confirm(Confirm::RESET, "")) return SW_NOT_SATISFIED;
    return reset() ? SW_OK : SW_STORE_FAILED;
}

/** \brief GET CHALLENGE: 8 random bytes, or a new ephemeral key for a P-256 credential. */
uint16_t cmdHostChallenge(TlvReader in, TlvWriter* out) {
    Tlv label;
    Tlv password;
    if (!in.expect(TAG_LABEL, &label) ||
        (!in.done() && (!in.expect(TAG_PASSWORD, &password) || password.len != PASSWORD_LEN || !in.done()))) {
        return SW_WRONG_DATA;
    }
    Credential c;
    uint16_t sw = find(label, &c);
    if (sw == SW_OK && password.value) sw = checkPassword(&c, password.value);
    if (sw != SW_OK) return sw;
    if (c.algorithm == ALG_AES128) {
        uint8_t challenge[scard::SCP_CHALLENGE_LEN];
        if (!scard::scpRandom(challenge, sizeof(challenge))) return SW_STORE_FAILED;
        out->raw(challenge, sizeof(challenge));
        return SW_OK;
    }
    g_ephemeral.valid = crypto::p256Generate(scard::scpRandom, g_ephemeral.scalar, g_ephemeral.point);
    if (!g_ephemeral.valid) return SW_STORE_FAILED;
    std::memcpy(g_ephemeral.name, c.name, sizeof(c.name));
    out->raw(g_ephemeral.point, sizeof(g_ephemeral.point));
    return SW_OK;
}

/** \brief SCP03 session keys; a card cryptogram is checked when the host sends one. */
uint16_t calculateSymmetric(const Credential& c, const Tlv& context, const Tlv& response, uint8_t* keys) {
    scard::ScpSessionKeys session;
    uint8_t expected[scard::SCP_CRYPTOGRAM_LEN];
    uint16_t sw = SW_OK;
    if (!scard::scp03SessionKeys(c.secret.key, c.secret.key + SCP_KEY_LEN, context.value, &session)) {
        sw = SW_STORE_FAILED;
    } else if (response.value &&
               (!scard::scp03Cryptogram(session.mac, scard::ScpCryptogram::Card, context.value, expected) ||
                !crypto::equalConstTime(expected, response.value, sizeof(expected)))) {
        sw = SW_WRONG_DATA;
    } else {
        std::memcpy(keys, &session, sizeof(session));
    }
    crypto::wipe(&session, sizeof(session));
    crypto::wipe(expected, sizeof(expected));
    return sw;
}

/**
 * \brief Session keys of the asymmetric authentication of a YubiHSM 2.
 *
 * The context is the ephemeral key of GET CHALLENGE and the one of the HSM. The
 * receipt of the HSM is the CMAC of both, the one of the HSM first.
 */
uint16_t calculateAsymmetric(const Credential& c, const Tlv& context, const uint8_t* hsmKey, const Tlv& receipt,
                             uint8_t* keys) {
    const uint8_t* hsmEphemeral = context.value + P256_POINT_LEN;
    if (!g_ephemeral.valid || std::strcmp(g_ephemeral.name, c.name) != 0 ||
        std::memcmp(g_ephemeral.point, context.value, P256_POINT_LEN) != 0) {
        return SW_NOT_SATISFIED;
    }
    uint8_t data[SCP_KEY_LEN + SESSION_KEYS_LEN];
    uint8_t signedPoints[2 * P256_POINT_LEN];
    uint8_t expected[RECEIPT_LEN];
    std::memcpy(signedPoints, hsmEphemeral, P256_POINT_LEN);
    std::memcpy(signedPoints + P256_POINT_LEN, g_ephemeral.point, P256_POINT_LEN);
    const bool ok = scard::scp11KeyData({g_ephemeral.scalar, hsmEphemeral}, {c.secret.key, hsmKey}, data, sizeof(data)) &&
                    crypto::aesCmac(data, SCP_KEY_LEN, signedPoints, sizeof(signedPoints), expected) &&
                    crypto::equalConstTime(expected, receipt.value, sizeof(expected));
    if (ok) std::memcpy(keys, data + SCP_KEY_LEN, SESSION_KEYS_LEN);
    crypto::wipe(data, sizeof(data));
    crypto::wipe(expected, sizeof(expected));
    crypto::wipe(&g_ephemeral, sizeof(g_ephemeral));
    return ok ? SW_OK : SW_WRONG_DATA;
}

uint16_t cmdCalculate(TlvReader in, TlvWriter* out) {
    Tlv label;
    Tlv context;
    Tlv hsmKey;
    Tlv response;
    Tlv password;
    if (!in.expect(TAG_LABEL, &label) || !in.expect(TAG_CONTEXT, &context) || !in.next(&password)) return SW_WRONG_DATA;
    if (password.tag == TAG_PUBLIC_KEY) {
        hsmKey = password;
        if (!in.next(&password)) return SW_WRONG_DATA;
    }
    if (password.tag == TAG_RESPONSE) {
        response = password;
        if (!in.next(&password)) return SW_WRONG_DATA;
    }
    if (password.tag != TAG_PASSWORD || password.len != PASSWORD_LEN || !in.done()) return SW_WRONG_DATA;

    Credential c;
    uint16_t sw = find(label, &c);
    if (sw != SW_OK) return sw;
    const bool asymmetric = c.algorithm == ALG_P256;
    const bool wellFormed = asymmetric
                                ? context.len == 2 * P256_POINT_LEN && hsmKey.len == P256_POINT_LEN && response.len == RECEIPT_LEN
                                : context.len == SCP_CONTEXT_LEN && !hsmKey.value &&
                                      (!response.value || response.len == scard::SCP_CRYPTOGRAM_LEN);
    if (!wellFormed) return SW_WRONG_DATA;
    sw = checkPassword(&c, password.value);
    if (sw != SW_OK) return sw;
    if (c.touch && (!g_confirm || !g_confirm(Confirm::USE, c.label))) return SW_NOT_TOUCHED;

    uint8_t keys[SESSION_KEYS_LEN];
    sw = asymmetric ? calculateAsymmetric(c, context, hsmKey.value, response, keys)
                    : calculateSymmetric(c, context, response, keys);
    if (sw == SW_OK) out->raw(keys, sizeof(keys));
    crypto::wipe(keys, sizeof(keys));
    return sw;
}

uint16_t cmdList(TlvWriter* out) {
    const size_t records = KeyStore::instance().list(STORE_NS, g_names, CREDENTIALS_MAX + 1);
    for (size_t i = 0; i < records; ++i) {
        if (g_names[i][0] != NAME_PREFIX) continue;
        Credential c;
        std::memcpy(c.name, g_names[i], sizeof(c.name));
        if (load(&c) != SW_OK) continue;
        const uint8_t head[] = {c.algorithm, static_cast<uint8_t>(c.touch)};
        out->header(TAG_LABEL_LIST, sizeof(head) + c.labelLen + 1);
        out->raw(head, sizeof(head));
        out->raw(c.label, c.labelLen);
        out->raw(&c.retries, 1);
    }
    return SW_OK;
}

uint16_t cmdGetPublicKey(TlvReader in, TlvWriter* out) {
    Tlv label;
    if (!in.expect(TAG_LABEL, &label) || !in.done()) return SW_WRONG_DATA;
    Credential c;
    const uint16_t sw = find(label, &c);
    if (sw != SW_OK) return sw;
    if (c.algorithm != ALG_P256) return SW_NOT_ASYMMETRIC;
    out->raw(c.point, sizeof(c.point));
    return SW_OK;
}

/** \brief Attempts left for the management key. An unavailable key store holds none, so the factory key applies. */
uint16_t cmdManagementRetries(TlvWriter* out) {
    uint8_t key[MANAGEMENT_KEY_LEN];
    uint8_t retries = RETRIES;
    const KeyStore::Result result = loadManagementKey(key, &retries);
    crypto::wipe(key, sizeof(key));
    if (result != KeyStore::Result::OK && result != KeyStore::Result::UNAVAILABLE) return storeStatus(result);
    out->raw(&retries, 1);
    return SW_OK;
}

constexpr uint8_t VERSION[] = {SCARD_YK_VERSION_MAJOR, SCARD_YK_VERSION_MINOR, SCARD_YK_VERSION_PATCH};

uint16_t reported(feedback_op_t op, uint16_t sw) {
    // checkManagementKey() and checkPassword() report a wrong secret themselves.
    if ((sw & 0xFFF0) != SW_RETRIES) {
        feedback_report(FEEDBACK_SVC_HSMAUTH, op, sw == SW_OK ? FEEDBACK_OK : FEEDBACK_FAILED);
    }
    return sw;
}

/** \brief Runs one complete command. */
uint16_t dispatch(const apdu_t& a, TlvWriter* out) {
    if (a.ins == INS_SELECT) {
        if (a.p1 != SELECT_BY_DF_NAME) return SW_WRONG_P1P2;
        crypto::wipe(&g_ephemeral, sizeof(g_ephemeral));
        out->put(TAG_VERSION, VERSION, sizeof(VERSION));
        return SW_OK;
    }
    const bool p1Ok = a.ins == INS_RESET             ? a.p1 == RESET_P1
                      : a.ins == INS_CHANGE_PASSWORD ? a.p1 == P1_WITH_PASSWORD || a.p1 == P1_WITH_MANAGEMENT_KEY
                                                     : a.p1 == 0;
    if (!p1Ok || a.p2 != (a.ins == INS_RESET ? RESET_P2 : 0)) return SW_WRONG_P1P2;
    const TlvReader in(a.data, a.lc);
    switch (a.ins) {
        case INS_PUT: return reported(FEEDBACK_OP_KEY_SOFTWARE, cmdPut(in));
        case INS_DELETE: return reported(FEEDBACK_OP_KEY_DELETE, cmdDelete(in));
        case INS_CALCULATE: return reported(FEEDBACK_OP_AUTHENTICATE, cmdCalculate(in, out));
        case INS_GET_HOST_CHALLENGE: return cmdHostChallenge(in, out);
        case INS_LIST: return cmdList(out);
        case INS_RESET: return reported(FEEDBACK_OP_RESET, cmdReset());
        case INS_VERSION: out->raw(VERSION, sizeof(VERSION)); return SW_OK;
        case INS_PUT_MANAGEMENT_KEY: return reported(FEEDBACK_OP_CHANGE_PIN, cmdPutManagementKey(in));
        case INS_GET_MANAGEMENT_RETRIES: return cmdManagementRetries(out);
        case INS_GET_PUBLIC_KEY: return cmdGetPublicKey(in, out);
        case INS_CHANGE_PASSWORD: return reported(FEEDBACK_OP_CHANGE_PIN, cmdChangePassword(a.p1, in));
        default: return SW_INS_NOT_SUPPORTED;
    }
}

/** \brief Appends a block to the command chain; `false` when it does not fit. */
bool appendChain(const apdu_t& a) {
    if (a.lc > sizeof(g_chain) - g_chainLen) return false;
    if (a.lc > 0) std::memcpy(g_chain + g_chainLen, a.data, a.lc);
    g_chainLen += a.lc;
    return true;
}

int processApdu(const uint8_t* cmd, size_t cmdLen, uint8_t* resp, size_t respMax) {
    const auto status = [resp](uint16_t sw) { return static_cast<int>(apdu_sw(resp, sw)); };
    apdu_t a;
    if (!apdu_parse(cmd, cmdLen, &a)) return status(SW_WRONG_LENGTH);
    if (a.cla == CLA_ISO7816 && a.ins == INS_GET_RESPONSE) return resp_chain_get_response(&g_out, &a, resp, respMax);
    resp_chain_clear(&g_out);
    if (a.cla != CLA_ISO7816 && a.cla != CLA_CHAIN) {
        resetChain();
        return status(SW_CLA_NOT_SUPPORTED);
    }
    const uint8_t header[sizeof(g_chainHeader)] = {a.ins, a.p1, a.p2};
    if (g_chainOpen && std::memcmp(header, g_chainHeader, sizeof(header)) != 0) resetChain();
    if (a.cla == CLA_CHAIN || g_chainOpen) {
        std::memcpy(g_chainHeader, header, sizeof(header));
        g_chainOpen = true;
        if (!appendChain(a)) {
            resetChain();
            return status(SW_WRONG_LENGTH);
        }
        if (a.cla == CLA_CHAIN) return status(SW_OK);
        a.data = g_chain;
        a.lc = static_cast<uint16_t>(g_chainLen);
    }
    TlvWriter out(g_response, sizeof(g_response));
    uint16_t sw = dispatch(a, &out);
    resetChain();
    if (!out.ok()) sw = SW_STORE_FAILED;
    if (sw != SW_OK) {
        crypto::wipe(g_response, out.size());
        return status(sw);
    }
    return resp_chain_emit(&g_out, out.size(), a.le, resp, respMax);
}

bool refusedWhileLocked(const apdu_t* a) {
    switch (a->ins) {
        case INS_RESET: return true;
        case INS_PUT:
        case INS_DELETE:
        case INS_PUT_MANAGEMENT_KEY: return managementKeyIsPublic();
        case INS_CHANGE_PASSWORD: return a->p1 == P1_WITH_MANAGEMENT_KEY && managementKeyIsPublic();
        default: return false;
    }
}

}  // namespace

const scard_applet_t* applet(ConfirmFn confirm) {
    static const uint8_t kAid[] = {0xA0, 0x00, 0x00, 0x05, 0x27, 0x21, 0x07, 0x01};
    static const scard_applet_t descriptor = {
        "hsmauth", kAid, sizeof(kAid), processApdu, endSession, refusedWhileLocked, FEEDBACK_SVC_HSMAUTH, 0,
    };
    g_confirm = confirm;
    return &descriptor;
}

bool reset() {
    crypto::wipe(&g_ephemeral, sizeof(g_ephemeral));
    const KeyStore::Result result = KeyStore::instance().eraseNamespace(STORE_NS);
    return result == KeyStore::Result::OK || result == KeyStore::Result::NOT_FOUND;
}

}  // namespace cdc::mod_hsmauth
