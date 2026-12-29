// Host unit tests for the PIV applet state machine (mod_piv).
//   - SELECT APT framing, partial AIDs, foreign AIDs and P1-P2
//   - CLA check, response chaining (rest dropped by any other command),
//     command chaining abandoned by an unrelated command
//   - VERIFY: retry query / wrong-PIN 63Cx / success / logout, strict format
//   - PIN-always: one key operation per VERIFY, reads in between allowed
//   - GET METADATA from the key table, PIN and PUK metadata
//   - GENERAL AUTHENTICATE gating and framing for every algorithm: digest
//     length, RSA block length, key agreement
//   - management-key mutual authentication (identity cipher): 3DES and AES
//     block sizes, P1 must name the key's algorithm, SET MANAGEMENT KEY rules
//   - GENERATE and IMPORT KEY: gating, algorithm ids, malformed and chained data
//   - GET DATA CHUID / Discovery object framing
//   - command-chaining reassembly for PUT DATA
//   - commands the badge lock refuses
//   - GET VERSION (major 5) and GET SERIAL (4 bytes from the state)
//   - object store: any object id, PIN-gated objects, one size limit for PUT
//     and GET, generated objects read-only
//   - PIN policy matrix AA/AB, retired slots, MOVE KEY
//   - CHANGE REFERENCE DATA on the badge PIN, the blocked PUK, the empty PIN
//   - own PIN mode: PIN, PUK, RESET RETRY COUNTER, SET PIN RETRIES
//   - touch policies (always, cached) and the management key with touch
//   - CHUID / CCC storage, ykman info surface, RESET
//   - ATTEST: certificate contents, authority key and certificate handling
//   - age-plugin-yubikey 0.6.0 APDU replay: --generate --type tag, --list, decrypt
// Storage and crypto of the backend: test_piv_keys.
// Run with: pio test -e native
//
// The applet reaches hardware only through piv_backend_t, injected here as an
// in-memory fake, so the whole command surface runs on the host.

#include <unity.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "cdc_log.h"

#include "../fakes/CryptoFake.h"
#include "../../../components/cdc_core/src/X509.cpp"
#include "../../../components/cdc_scard/src/apdu.cpp"
#include "../../../components/cdc_scard/src/resp_chain.cpp"
#include "../../../components/mod_piv/src/piv_tlv.cpp"
#include "../../../components/mod_piv/src/piv_objects.cpp"
#include "../../../components/mod_piv/src/piv_applet.cpp"

extern "C" void log_write(log_level_t, const char*, const char*, ...) {}

// Feedback reports to the badge user, recorded in order.
struct Report {
    feedback_service_t service;
    feedback_op_t op;
    feedback_result_t result;
    int remaining;
};
static std::vector<Report> g_reports;
extern "C" void feedback_report(feedback_service_t service, feedback_op_t op, feedback_result_t result) {
    g_reports.push_back({service, op, result, FEEDBACK_REMAINING_UNKNOWN});
}
extern "C" void feedback_report_verify(feedback_service_t service, bool accepted, int remaining) {
    const feedback_result_t result = accepted         ? FEEDBACK_OK
                                     : remaining == 0 ? FEEDBACK_BLOCKED
                                                      : FEEDBACK_WRONG;
    g_reports.push_back({service, FEEDBACK_OP_VERIFY, result, remaining});
}

using namespace cdc::mod_piv;

static void assertReport(size_t i, feedback_op_t op, feedback_result_t result,
                         int remaining = FEEDBACK_REMAINING_UNKNOWN) {
    TEST_ASSERT_TRUE(i < g_reports.size());
    TEST_ASSERT_EQUAL(FEEDBACK_SVC_PIV, g_reports[i].service);
    TEST_ASSERT_EQUAL(op, g_reports[i].op);
    TEST_ASSERT_EQUAL(result, g_reports[i].result);
    TEST_ASSERT_EQUAL_INT(remaining, g_reports[i].remaining);
}

// --- fake backend ----------------------------------------------------------
struct FakeKey {
    piv_key_info_t info;
    uint8_t mark;  // fills the public key, so that keys can be told apart
};

struct FakeSecret {
    std::string value;
    uint8_t total = 3;
    uint8_t remaining = 3;
    bool isDefault = true;
};

struct Fake {
    std::map<uint8_t, FakeKey> keys;
    uint8_t nextMark = 0x10;
    uint16_t keyStatus = PIV_SW_OK;  // answer of generate, import, move and delete
    std::vector<uint8_t> signedInput;
    std::vector<std::vector<uint8_t>> importParts;
    bool ownPin = false;
    FakeSecret ownValues[2];  // PIN, PUK
    std::string pin = "123456";
    const char* duressPin = "4711";
    uint8_t retries = 3;
    bool blocked = false;
    uint8_t witness[16];
    bool rngReturns = true;
    piv_state_t state;
    // Touch confirmations: calls, the answer the fake button gives, last request.
    int touchCalls = 0;
    bool touchAnswer = true;
    piv_touch_reason_t touchReason = PIV_TOUCH_KEY;
    uint8_t touchKey = 0;
    bool touchCached = false;
    int resets = 0;
};
static Fake g_fake;

static bool inChip(uint8_t ref, uint8_t alg) {
    return (ref == PIV_KEY_9A || ref == PIV_KEY_9C || ref == PIV_KEY_9E) &&
           (alg == PIV_ALG_ECC_P256 || alg == PIV_ALG_ED25519);
}
static void putKey(uint8_t ref, uint8_t alg = PIV_ALG_ECC_P256, uint8_t origin = PIV_ORIGIN_GENERATED,
                   uint8_t pinPolicy = PIV_PIN_POLICY_DEFAULT, uint8_t touchPolicy = PIV_TOUCH_POLICY_DEFAULT) {
    g_fake.keys[ref] = {{alg, {pinPolicy, touchPolicy}, origin, !inChip(ref, alg)}, g_fake.nextMark++};
}
static const uint8_t* policyOf(uint8_t ref) { return g_fake.keys.at(ref).info.policy; }

static bool fkInfo(uint8_t ref, piv_key_info_t* out) {
    const auto it = g_fake.keys.find(ref);
    if (it == g_fake.keys.end()) return false;
    *out = it->second.info;
    return true;
}
static bool fkAbsent(uint8_t ref) { return g_fake.keys.count(ref) == 0; }
static size_t fkPublic(uint8_t ref, uint8_t* out, size_t outMax) {
    const auto it = g_fake.keys.find(ref);
    if (it == g_fake.keys.end()) return 0;
    const uint8_t alg = it->second.info.alg;
    size_t n = 0;
    if (const size_t rsa = pivRsaLen(alg)) {
        std::vector<uint8_t> modulus(rsa, it->second.mark);
        modulus[0] = 0xC0;
        const uint8_t e[] = {1, 0, 1};
        TEST_ASSERT_TRUE(tlvWrite(out, outMax, &n, PIV_TAG_RSA_MODULUS, modulus.data(), rsa));
        TEST_ASSERT_TRUE(tlvWrite(out, outMax, &n, PIV_TAG_RSA_EXPONENT, e, sizeof(e)));
        return n;
    }
    const bool nist = alg == PIV_ALG_ECC_P256 || alg == PIV_ALG_ECC_P384;
    std::vector<uint8_t> point(nist ? 1 + 2 * pivEccKeyLen(alg) : 32, it->second.mark);
    if (nist) point[0] = 0x04;
    TEST_ASSERT_TRUE(tlvWrite(out, outMax, &n, PIV_TAG_PUBKEY_POINT, point.data(), point.size()));
    return n;
}
static uint16_t fkGenerate(uint8_t ref, uint8_t alg, const uint8_t policy[PIV_POLICY_LEN]) {
    if (g_fake.keyStatus == PIV_SW_OK) putKey(ref, alg, PIV_ORIGIN_GENERATED, policy[0], policy[1]);
    return g_fake.keyStatus;
}
static uint16_t fkImport(uint8_t ref, uint8_t alg, const piv_bytes_t* parts, const uint8_t policy[PIV_POLICY_LEN]) {
    g_fake.importParts.clear();
    for (int i = 0; i < (pivRsaLen(alg) != 0 ? PIV_RSA_PARTS : 1); i++) {
        g_fake.importParts.emplace_back(parts[i].data, parts[i].data + parts[i].len);
    }
    const auto& first = g_fake.importParts[0];
    if (std::vector<uint8_t>(first.size(), 0) == first) return PIV_SW_DATA_INVALID;
    if (g_fake.keyStatus == PIV_SW_OK) putKey(ref, alg, PIV_ORIGIN_IMPORTED, policy[0], policy[1]);
    return g_fake.keyStatus;
}
static size_t fkSign(uint8_t ref, const uint8_t* in, size_t inLen, uint8_t* out) {
    g_fake.signedInput.assign(in, in + inLen);
    const uint8_t alg = g_fake.keys.at(ref).info.alg;
    if (pivRsaLen(alg) != 0) {
        memset(out, 0x77, inLen);
        return inLen;
    }
    if (alg == PIV_ALG_ED25519) {
        memset(out, 0x66, 64);
        return 64;
    }
    const uint8_t der[] = {0x30, 0x06, 0x02, 0x01, 0x11, 0x02, 0x01, 0x22};
    memcpy(out, der, sizeof(der));
    return sizeof(der);
}
static size_t fkAgree(uint8_t ref, const uint8_t*, size_t peerLen, uint8_t* out) {
    const piv_key_info_t& info = g_fake.keys.at(ref).info;
    const bool nist = info.alg == PIV_ALG_ECC_P256 || info.alg == PIV_ALG_ECC_P384;
    const size_t len = pivEccKeyLen(info.alg);
    if (!info.software || info.alg == PIV_ALG_ED25519 || peerLen != (nist ? 1 + 2 * len : 32)) return 0;
    memset(out, 0x5A, len);
    return len;
}
static uint16_t fkMove(uint8_t dst, uint8_t src) {
    if (g_fake.keyStatus == PIV_SW_OK) {
        g_fake.keys[dst] = g_fake.keys.at(src);
        g_fake.keys.erase(src);
    }
    return g_fake.keyStatus;
}
static uint16_t fkDelete(uint8_t ref) {
    if (g_fake.keyStatus == PIV_SW_OK) g_fake.keys.erase(ref);
    return g_fake.keyStatus;
}
static bool fkOwnPin() { return g_fake.ownPin; }
static FakeSecret& ownValue(uint8_t ref) { return g_fake.ownValues[ref == PIV_KEY_PUK ? 1 : 0]; }
static void fkPinInfo(uint8_t ref, piv_pin_info_t* out) {
    if (g_fake.ownPin) {
        const FakeSecret& v = ownValue(ref);
        *out = {v.total, v.remaining, v.isDefault};
    } else {
        *out = {3, ref == PIV_KEY_PIN && !g_fake.blocked ? g_fake.retries : static_cast<uint8_t>(0), false};
    }
}
static std::string fieldOf(const uint8_t* field) { return std::string(reinterpret_cast<const char*>(field), 8); }
static bool fkOwnVerify(uint8_t ref, const uint8_t field[PIV_PIN_FIELD_LEN]) {
    FakeSecret& v = ownValue(ref);
    TEST_ASSERT_TRUE_MESSAGE(v.remaining > 0, "a blocked value is not compared");
    if (fieldOf(field) == v.value) {
        v.remaining = v.total;
        return true;
    }
    v.remaining--;
    return false;
}
static bool fkOwnSet(uint8_t ref, const uint8_t field[PIV_PIN_FIELD_LEN]) {
    FakeSecret& v = ownValue(ref);
    v = {fieldOf(field), v.total, v.total, false};
    return true;
}
static uint32_t g_pinEpoch = 0;
static bool fkOwnFactory(uint8_t pinRetries, uint8_t pukRetries) {
    g_fake.ownValues[0] = {"123456\xFF\xFF", pinRetries, pinRetries, true};
    g_fake.ownValues[1] = {"12345678", pukRetries, pukRetries, true};
    g_pinEpoch++;
    return true;
}
static bool fkPinVerify(const char* pin) {
    if (strcmp(pin, g_fake.pin.c_str()) == 0) return true;
    g_fake.retries--;
    return false;
}
// Badge rules: 4 to 8 digits, current PIN counts like VERIFY.
static piv_pin_change_t fkPinChange(const char* current, const char* next) {
    if (strlen(next) < 4 || strlen(next) > 8 || strcmp(next, g_fake.duressPin) == 0)
        return PIV_PIN_NEW_REJECTED;
    if (!fkPinVerify(current)) return PIV_PIN_WRONG;
    g_fake.pin = next;
    return PIV_PIN_CHANGED;
}
static uint32_t fkPinEpoch() { return g_pinEpoch; }
static bool fkMgmtEncrypt(const uint8_t* in, uint8_t* out) {
    memcpy(out, in, pivMgmtBlockLen(g_fake.state.mgmt_alg));
    return true;
}
static bool fkMgmtSetKey(uint8_t alg, const uint8_t*, uint8_t, bool touch) {
    g_fake.state.mgmt_alg = alg;
    g_fake.state.mgmt_is_default = 0;
    g_fake.state.mgmt_touch = touch ? 1 : 0;
    return true;
}
static bool fkTouchConfirm(piv_touch_reason_t reason, uint8_t keyRef, bool cached) {
    g_fake.touchCalls++;
    g_fake.touchReason = reason;
    g_fake.touchKey = keyRef;
    g_fake.touchCached = cached;
    return g_fake.touchAnswer;
}
static bool fkKeySetTouch(uint8_t ref, uint8_t touchPolicy) {
    g_fake.keys.at(ref).info.policy[PIV_POLICY_TOUCH] = touchPolicy;
    return true;
}
static bool fkStateLoad(piv_state_t* out) { *out = g_fake.state; return true; }
static std::map<uint32_t, std::vector<uint8_t>> g_objects;
static int fkObjectLoad(uint32_t obj, uint8_t* out, size_t outMax) {
    auto it = g_objects.find(obj);
    if (it == g_objects.end() || it->second.size() > outMax) return -1;
    memcpy(out, it->second.data(), it->second.size());
    return static_cast<int>(it->second.size());
}
static uint16_t g_storeResult = PIV_SW_OK;
static uint16_t fkObjectStore(uint32_t obj, const uint8_t* data, size_t len) {
    if (g_storeResult != PIV_SW_OK) return g_storeResult;
    if (len == 0) g_objects.erase(obj);
    else g_objects[obj].assign(data, data + len);
    return PIV_SW_OK;
}
static bool fkReset() {
    g_fake.resets++;
    g_fake.keys.clear();
    g_objects.clear();
    return true;
}
static bool fkRng(uint8_t* buf, size_t len) {
    if (!g_fake.rngReturns) return false;
    for (size_t i = 0; i < len; i++) buf[i] = static_cast<uint8_t>(0x40 + i);
    if (len == 16) memcpy(g_fake.witness, buf, 16);
    return true;
}

static const piv_backend_t kBackend = {
    fkInfo, fkAbsent, fkPublic, fkGenerate, fkImport, fkSign, fkAgree, fkMove, fkDelete,
    fkOwnPin, fkPinInfo, fkPinEpoch, fkPinVerify, fkPinChange, fkOwnVerify, fkOwnSet, fkOwnFactory,
    fkMgmtEncrypt, fkMgmtSetKey, fkTouchConfirm,
    fkKeySetTouch,
    fkStateLoad, fkObjectLoad, fkObjectStore, fkReset, fkRng,
};

static const scard_applet_t* g_applet = nullptr;
static uint8_t g_resp[2048];

void setUp() {
    g_fake = Fake{};
    g_objects.clear();
    g_reports.clear();
    memset(&g_fake.state, 0, sizeof(g_fake.state));
    g_fake.state.version = 1;
    g_fake.state.mgmt_alg = PIV_ALG_TDES;
    g_fake.state.mgmt_is_default = 1;
    for (int i = 0; i < 16; i++) g_fake.state.guid[i] = static_cast<uint8_t>(i + 1);
    const uint8_t serial[PIV_SERIAL_LEN] = {0x01, 0x23, 0x45, 0x67};
    memcpy(g_fake.state.serial, serial, sizeof(serial));
    piv_set_backend(&kBackend);
    g_applet = piv_applet();
    g_applet->deselect();
}
void tearDown() {}

static int send(const uint8_t* apdu, size_t len) {
    return g_applet->process_apdu(apdu, len, g_resp, sizeof(g_resp));
}
static uint16_t swOf(int n) {
    return static_cast<uint16_t>((g_resp[n - 2] << 8) | g_resp[n - 1]);
}

static int sendSelect(const uint8_t* aid, uint8_t len, uint8_t p1 = 0x04) {
    uint8_t apdu[32] = {0x00, 0xA4, p1, 0x00, len};
    memcpy(apdu + 5, aid, len);
    return send(apdu, 5u + len);
}

static void test_select_partial_and_foreign_aid() {
    // RID only, RID + application, full AID.
    const uint8_t lens[] = {5, 9, 11};
    for (uint8_t n : lens) {
        int r = sendSelect(kPivAid, n);
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, swOf(r));
        TEST_ASSERT_EQUAL_HEX8(PIV_TAG_APT, g_resp[0]);
    }
    static const uint8_t foreign[] = {0xA0, 0x00, 0x00, 0x05, 0x27, 0x47, 0x11, 0x17};
    int r = sendSelect(foreign, sizeof(foreign));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_FILE_NOT_FOUND, swOf(r));
    r = sendSelect(kPivAid, 4);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_FILE_NOT_FOUND, swOf(r));
    r = sendSelect(kPivAid, sizeof(kPivAid), 0x00);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_INCORRECT_P1P2, swOf(r));
}

static void test_cla_other_than_iso_or_chain_refused() {
    uint8_t query[] = {0x80, 0x20, 0x00, 0x80};
    int n = send(query, sizeof(query));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_CLA_NOT_SUPPORTED, swOf(n));
}

static void test_get_response_rest_dropped_by_next_command() {
    // SELECT with Le = 4 leaves the rest of the APT pending.
    uint8_t apdu[32] = {0x00, 0xA4, 0x04, 0x00, PIV_AID_LEN};
    memcpy(apdu + 5, kPivAid, PIV_AID_LEN);
    apdu[5 + PIV_AID_LEN] = 0x04;
    int n = send(apdu, 6 + PIV_AID_LEN);
    TEST_ASSERT_EQUAL_INT(6, n);
    TEST_ASSERT_EQUAL_HEX8(0x61, g_resp[4]);

    uint8_t getResp[] = {0x00, 0xC0, 0x00, 0x00, 0x02};
    n = send(getResp, sizeof(getResp));
    TEST_ASSERT_EQUAL_INT(4, n);
    TEST_ASSERT_EQUAL_HEX8(0x61, g_resp[2]);

    // Any other command drops the rest.
    uint8_t query[] = {0x00, 0x20, 0x00, 0x80};
    send(query, sizeof(query));
    n = send(getResp, sizeof(getResp));
    TEST_ASSERT_EQUAL_HEX16(0x6985, swOf(n));
}

static void test_select_abandons_open_chain() {
    uint8_t block[] = {0x10, 0xDB, 0x3F, 0xFF, 0x02, 0x5C, 0x03};
    int n = send(block, sizeof(block));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, swOf(n));
    n = sendSelect(kPivAid, sizeof(kPivAid));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, swOf(n));
    TEST_ASSERT_EQUAL_HEX8(PIV_TAG_APT, g_resp[0]);
}

static void test_verify_success_and_logout() {
    uint8_t ok[] = {0x00, 0x20, 0x00, 0x80, 0x08,
                    '1', '2', '3', '4', '5', '6', 0xFF, 0xFF};
    int n = send(ok, sizeof(ok));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, swOf(n));

    // After verify, retry query reports 9000.
    uint8_t query[] = {0x00, 0x20, 0x00, 0x80};
    n = send(query, sizeof(query));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, swOf(n));

    // Logout (P1=FF) then query reports the counter again.
    uint8_t logout[] = {0x00, 0x20, 0xFF, 0x80};
    n = send(logout, sizeof(logout));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, swOf(n));
    n = send(query, sizeof(query));
    TEST_ASSERT_EQUAL_HEX16(0x63C3, swOf(n));
}

static void verifyPin() {
    uint8_t ok[] = {0x00, 0x20, 0x00, 0x80, 0x08,
                    '1', '2', '3', '4', '5', '6', 0xFF, 0xFF};
    send(ok, sizeof(ok));
}

static void test_pin_change_elsewhere_ends_verified_pin() {
    verifyPin();
    uint8_t query[] = {0x00, 0x20, 0x00, 0x80};
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, swOf(send(query, sizeof(query))));

    g_pinEpoch++;  // a wrong PIN or a PIN change on another input path
    TEST_ASSERT_EQUAL_HEX16(0x63C3, swOf(send(query, sizeof(query))));
}

static void test_general_auth_sign_requires_pin() {
    putKey(PIV_KEY_9A);
    // 7C { 82 00, 81 20 <32-byte digest> }
    uint8_t inner[40];
    size_t ip = 0;
    tlvWrite(inner, sizeof(inner), &ip, PIV_TAG_RESPONSE, nullptr, 0);
    uint8_t digest[32]; memset(digest, 0x5A, 32);
    tlvWrite(inner, sizeof(inner), &ip, PIV_TAG_CHALLENGE, digest, 32);
    uint8_t data[64]; size_t dp = 0;
    tlvWrite(data, sizeof(data), &dp, PIV_TAG_DYN_AUTH, inner, ip);

    uint8_t apdu[80] = {0x00, 0x87, PIV_ALG_ECC_P256, PIV_KEY_9A, static_cast<uint8_t>(dp)};
    memcpy(apdu + 5, data, dp);
    apdu[5 + dp] = 0x00;  // Le

    int n = send(apdu, 5 + dp + 1);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, swOf(n));

    verifyPin();
    n = send(apdu, 5 + dp + 1);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, swOf(n));
    // Response wrapped in 7C, inner tag 82, inner DER SEQUENCE.
    TEST_ASSERT_EQUAL_HEX8(PIV_TAG_DYN_AUTH, g_resp[0]);
    const uint8_t* v = nullptr; size_t vl = 0;
    TEST_ASSERT_TRUE(tlvFind(g_resp, n - 2, PIV_TAG_DYN_AUTH, &v, &vl));
    const uint8_t* sig = nullptr; size_t sl = 0;
    TEST_ASSERT_TRUE(tlvFind(v, vl, PIV_TAG_RESPONSE, &sig, &sl));
    TEST_ASSERT_EQUAL_HEX8(0x30, sig[0]);  // DER SEQUENCE
}

// Mutual authentication with P1 = alg; returns the SW of the failing or last step.
static uint16_t mgmtAuthAs(uint8_t alg) {
    // Step 1: request witness (7C { 80 00 }).
    uint8_t inner1[4]; size_t ip1 = 0;
    tlvWrite(inner1, sizeof(inner1), &ip1, PIV_TAG_WITNESS, nullptr, 0);
    uint8_t d1[16]; size_t dp1 = 0;
    tlvWrite(d1, sizeof(d1), &dp1, PIV_TAG_DYN_AUTH, inner1, ip1);
    uint8_t a1[32] = {0x00, 0x87, alg, PIV_KEY_9B, static_cast<uint8_t>(dp1)};
    memcpy(a1 + 5, d1, dp1);
    a1[5 + dp1] = 0x00;
    int n = send(a1, 5 + dp1 + 1);
    if (swOf(n) != PIV_SW_OK) return swOf(n);

    // Recover the (identity-encrypted) witness from the response.
    const uint8_t* tmpl = nullptr; size_t tl = 0;
    tlvFind(g_resp, n - 2, PIV_TAG_DYN_AUTH, &tmpl, &tl);
    const uint8_t* wit = nullptr; size_t wl = 0;
    tlvFind(tmpl, tl, PIV_TAG_WITNESS, &wit, &wl);
    TEST_ASSERT_EQUAL_size_t(pivMgmtBlockLen(alg), wl);
    uint8_t witness[16]; memcpy(witness, wit, wl);

    // Step 2: return witness + our challenge, one block each.
    uint8_t chal[16]; memset(chal, 0x77, sizeof(chal));
    uint8_t inner2[48]; size_t ip2 = 0;
    tlvWrite(inner2, sizeof(inner2), &ip2, PIV_TAG_WITNESS, witness, wl);
    tlvWrite(inner2, sizeof(inner2), &ip2, PIV_TAG_CHALLENGE, chal, wl);
    uint8_t d2[64]; size_t dp2 = 0;
    tlvWrite(d2, sizeof(d2), &dp2, PIV_TAG_DYN_AUTH, inner2, ip2);
    uint8_t a2[80] = {0x00, 0x87, alg, PIV_KEY_9B, static_cast<uint8_t>(dp2)};
    memcpy(a2 + 5, d2, dp2);
    a2[5 + dp2] = 0x00;
    n = send(a2, 5 + dp2 + 1);
    return swOf(n);
}

static void doMgmtAuth() {
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, mgmtAuthAs(g_fake.state.mgmt_alg));
}

static void test_mgmt_auth_then_generate() {
    // AC { 80 01 11 }
    uint8_t inner[8]; size_t ip = 0;
    uint8_t alg = PIV_ALG_ECC_P256;
    tlvWrite(inner, sizeof(inner), &ip, 0x80, &alg, 1);
    uint8_t data[16]; size_t dp = 0;
    tlvWrite(data, sizeof(data), &dp, PIV_TAG_ALG_ID, inner, ip);
    uint8_t apdu[32] = {0x00, 0x47, 0x00, PIV_KEY_9A, static_cast<uint8_t>(dp)};
    memcpy(apdu + 5, data, dp);
    apdu[5 + dp] = 0x00;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, swOf(send(apdu, 5 + dp + 1)));

    doMgmtAuth();
    int n = send(apdu, 5 + dp + 1);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, swOf(n));
    TEST_ASSERT_EQUAL_HEX8(0x7F, g_resp[0]);  // 7F49 public-key template
    TEST_ASSERT_EQUAL_HEX8(0x49, g_resp[1]);
}

static void test_get_data_chuid_and_discovery() {
    // CHUID: 5C 03 5F C1 02
    uint8_t chuid[] = {0x00, 0xCB, 0x3F, 0xFF, 0x05, 0x5C, 0x03, 0x5F, 0xC1, 0x02, 0x00};
    int n = send(chuid, sizeof(chuid));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, swOf(n));
    TEST_ASSERT_EQUAL_HEX8(PIV_TAG_DATA_OBJECT, g_resp[0]);  // wrapped in 0x53

    // Discovery: 5C 01 7E -> bare 7E, not wrapped in 53.
    uint8_t disc[] = {0x00, 0xCB, 0x3F, 0xFF, 0x03, 0x5C, 0x01, 0x7E, 0x00};
    n = send(disc, sizeof(disc));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, swOf(n));
    TEST_ASSERT_EQUAL_HEX8(PIV_TAG_DISCOVERY, g_resp[0]);
}

static bool refusedLocked(uint8_t ins, uint8_t p2 = 0, uint16_t lc = 0) {
    apdu_t a = {};
    a.ins = ins;
    a.p2 = p2;
    a.lc = lc;
    return piv_applet()->refused_while_locked(&a);
}

void test_refused_while_locked() {
    TEST_ASSERT_NOT_NULL(piv_applet()->refused_while_locked);
    // The PIN and a changed management key guard these commands.
    static const uint8_t kAllowed[] = {PIV_INS_SELECT, PIV_INS_GET_DATA, PIV_INS_VERIFY,
                                       PIV_INS_CHANGE_REFERENCE, PIV_INS_GENERATE_KEYPAIR,
                                       PIV_INS_PUT_DATA, PIV_INS_IMPORT_KEY, PIV_INS_SET_MGMT_KEY,
                                       PIV_INS_GET_METADATA, PIV_INS_GET_RESPONSE};
    for (uint8_t ins : kAllowed) TEST_ASSERT_FALSE(refusedLocked(ins));
    static const uint8_t kRefused[] = {PIV_INS_RESET, PIV_INS_MOVE_KEY, PIV_INS_ATTEST, PIV_INS_SET_PIN_RETRIES};
    for (uint8_t ins : kRefused) TEST_ASSERT_TRUE(refusedLocked(ins));

    // The factory management key is public.
    TEST_ASSERT_TRUE(refusedLocked(PIV_INS_GENERAL_AUTH, PIV_KEY_9B));
    g_fake.state.mgmt_is_default = 0;
    TEST_ASSERT_FALSE(refusedLocked(PIV_INS_GENERAL_AUTH, PIV_KEY_9B));

    // Keys: refused only when neither the PIN nor the touch policy asks.
    putKey(PIV_KEY_9A);
    putKey(PIV_KEY_9E);
    TEST_ASSERT_FALSE(refusedLocked(PIV_INS_GENERAL_AUTH, PIV_KEY_9A));
    TEST_ASSERT_TRUE(refusedLocked(PIV_INS_GENERAL_AUTH, PIV_KEY_9E));  // slot default
    const uint8_t k = PIV_KEY_RETIRED_FIRST;
    putKey(k, PIV_ALG_RSA2048, PIV_ORIGIN_IMPORTED, PIV_PIN_POLICY_NEVER, PIV_TOUCH_POLICY_NEVER);
    TEST_ASSERT_TRUE(refusedLocked(PIV_INS_GENERAL_AUTH, k));
    putKey(k, PIV_ALG_RSA2048, PIV_ORIGIN_IMPORTED, PIV_PIN_POLICY_NEVER, PIV_TOUCH_POLICY_CACHED);
    TEST_ASSERT_FALSE(refusedLocked(PIV_INS_GENERAL_AUTH, k));
    putKey(k, PIV_ALG_RSA2048, PIV_ORIGIN_IMPORTED, PIV_PIN_POLICY_ONCE, PIV_TOUCH_POLICY_NEVER);
    TEST_ASSERT_FALSE(refusedLocked(PIV_INS_GENERAL_AUTH, k));

    // The factory PIN and PUK of the own PIN mode are public too. A query of
    // the counter tells nothing secret.
    for (uint8_t ref : {PIV_KEY_PIN, PIV_KEY_PUK}) TEST_ASSERT_FALSE(refusedLocked(PIV_INS_CHANGE_REFERENCE, ref, 16));
    g_fake.ownPin = true;
    fkOwnFactory(3, 3);
    TEST_ASSERT_TRUE(refusedLocked(PIV_INS_VERIFY, PIV_KEY_PIN, 8));
    TEST_ASSERT_FALSE(refusedLocked(PIV_INS_VERIFY, PIV_KEY_PIN, 0));
    TEST_ASSERT_TRUE(refusedLocked(PIV_INS_CHANGE_REFERENCE, PIV_KEY_PIN, 16));
    TEST_ASSERT_TRUE(refusedLocked(PIV_INS_CHANGE_REFERENCE, PIV_KEY_PUK, 16));
    TEST_ASSERT_TRUE(refusedLocked(PIV_INS_RESET_RETRY, PIV_KEY_PIN, 16));
    g_fake.ownValues[0].isDefault = false;
    TEST_ASSERT_FALSE(refusedLocked(PIV_INS_VERIFY, PIV_KEY_PIN, 8));
    TEST_ASSERT_TRUE(refusedLocked(PIV_INS_RESET_RETRY, PIV_KEY_PIN, 16));
    g_fake.ownValues[1].isDefault = false;
    TEST_ASSERT_FALSE(refusedLocked(PIV_INS_RESET_RETRY, PIV_KEY_PIN, 16));
}

static void test_get_version_and_serial() {
    // Short APDUs without Le, as yubikey.rs sends them, and with Le = 00.
    uint8_t version[] = {0x00, 0xFD, 0x00, 0x00, 0x00};
    int n = send(version, sizeof(version));
    TEST_ASSERT_EQUAL_INT(5, n);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, swOf(n));
    TEST_ASSERT_EQUAL_UINT8(5, g_resp[0]);
    TEST_ASSERT_TRUE(g_resp[1] >= 3);  // 5.3: metadata

    uint8_t serial[] = {0x00, 0xF8, 0x00, 0x00};
    n = send(serial, sizeof(serial));
    TEST_ASSERT_EQUAL_INT(PIV_SERIAL_LEN + 2, n);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(g_fake.state.serial, g_resp, PIV_SERIAL_LEN);
    n = send(serial, sizeof(serial));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(g_fake.state.serial, g_resp, PIV_SERIAL_LEN);
}

// GENERATE on keyRef with optional AA / AB policy bytes (0 = absent).
static uint16_t generateKey(uint8_t keyRef, uint8_t pinPolicy = 0, uint8_t touchPolicy = 0,
                            uint8_t alg = PIV_ALG_ECC_P256) {
    uint8_t inner[16]; size_t ip = 0;
    tlvWrite(inner, sizeof(inner), &ip, 0x80, &alg, 1);
    if (pinPolicy) tlvWrite(inner, sizeof(inner), &ip, PIV_TAG_PIN_POLICY, &pinPolicy, 1);
    if (touchPolicy) tlvWrite(inner, sizeof(inner), &ip, PIV_TAG_TOUCH_POLICY, &touchPolicy, 1);
    uint8_t data[24]; size_t dp = 0;
    tlvWrite(data, sizeof(data), &dp, PIV_TAG_ALG_ID, inner, ip);
    uint8_t apdu[40] = {0x00, 0x47, 0x00, keyRef, 0x00, 0x00, static_cast<uint8_t>(dp)};
    memcpy(apdu + 7, data, dp);
    return swOf(send(apdu, 7 + dp + 2));  // extended, Le: any
}

// GENERAL AUTHENTICATE on keyRef: 7C { 82 00, <tag> <value> }, as an extended APDU.
static int authenticate(uint8_t keyRef, uint8_t tag, const uint8_t* value, size_t valueLen,
                        uint8_t alg = PIV_ALG_ECC_P256) {
    static uint8_t inner[1200]; size_t ip = 0;
    TEST_ASSERT_TRUE(tlvWrite(inner, sizeof(inner), &ip, PIV_TAG_RESPONSE, nullptr, 0));
    TEST_ASSERT_TRUE(tlvWrite(inner, sizeof(inner), &ip, tag, value, valueLen));
    static uint8_t apdu[1300] = {0x00, 0x87};
    apdu[2] = alg;
    apdu[3] = keyRef;
    size_t dp = 0;
    TEST_ASSERT_TRUE(tlvWrite(apdu + 7, sizeof(apdu) - 9, &dp, PIV_TAG_DYN_AUTH, inner, ip));
    apdu[5] = static_cast<uint8_t>(dp >> 8);
    apdu[6] = static_cast<uint8_t>(dp);
    apdu[7 + dp] = apdu[8 + dp] = 0;  // Le: any
    return send(apdu, 9 + dp);
}

static uint16_t signWith(uint8_t keyRef) {
    uint8_t digest[32]; memset(digest, 0x5A, sizeof(digest));
    return swOf(authenticate(keyRef, PIV_TAG_CHALLENGE, digest, sizeof(digest)));
}

static void test_retired_slot_bounds() {
    doMgmtAuth();
    const uint8_t last = PIV_KEY_RETIRED_FIRST + PIV_RETIRED_KEYS - 1;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generateKey(PIV_KEY_RETIRED_FIRST, PIV_PIN_POLICY_NEVER));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generateKey(last, PIV_PIN_POLICY_NEVER));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_WRONG_P1P2, generateKey(last + 1));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_WRONG_P1P2, generateKey(0x96));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, signWith(last));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_WRONG_P1P2, signWith(last + 1));
}

static void test_pin_policy_matrix() {
    const uint8_t k = PIV_KEY_RETIRED_FIRST;
    // Never: no VERIFY needed.
    doMgmtAuth();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generateKey(k, PIV_PIN_POLICY_NEVER));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, signWith(k));
    // Once: refused before VERIFY, then any number of operations.
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generateKey(k, PIV_PIN_POLICY_ONCE));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, signWith(k));
    verifyPin();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, signWith(k));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, signWith(k));
    // Always: one operation per VERIFY.
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generateKey(k, PIV_PIN_POLICY_ALWAYS));
    verifyPin();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, signWith(k));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, signWith(k));
    // Default resolves to the slot default and is stored as such.
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generateKey(k));
    TEST_ASSERT_EQUAL_HEX8(PIV_PIN_POLICY_ONCE, policyOf(k)[PIV_POLICY_PIN]);
    TEST_ASSERT_EQUAL_HEX8(PIV_TOUCH_POLICY_NEVER, policyOf(k)[PIV_POLICY_TOUCH]);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generateKey(PIV_KEY_9C));
    TEST_ASSERT_EQUAL_HEX8(PIV_PIN_POLICY_ALWAYS, policyOf(PIV_KEY_9C)[PIV_POLICY_PIN]);
    // Out-of-range PIN and touch policies: refused.
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, generateKey(k, 0x04));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, generateKey(k, PIV_PIN_POLICY_NEVER, 0x04));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generateKey(k, PIV_PIN_POLICY_NEVER, PIV_TOUCH_POLICY_NEVER));
}

static void test_ecdh_on_retired_slot() {
    doMgmtAuth();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generateKey(PIV_KEY_RETIRED_FIRST, PIV_PIN_POLICY_NEVER));
    uint8_t point[65]; point[0] = 0x04; memset(point + 1, 0x11, 64);
    int n = authenticate(PIV_KEY_RETIRED_FIRST, PIV_TAG_EXP, point, sizeof(point));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, swOf(n));
    // 7C 22 82 20 <shared X>
    const uint8_t head[] = {0x7C, 0x22, 0x82, 0x20};
    TEST_ASSERT_EQUAL_INT(sizeof(head) + 32 + 2, n);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(head, g_resp, sizeof(head));
    // A hardware slot has no ECDH.
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generateKey(PIV_KEY_9A, PIV_PIN_POLICY_NEVER));
    n = authenticate(PIV_KEY_9A, PIV_TAG_EXP, point, sizeof(point));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, swOf(n));
    // Empty slot.
    n = authenticate(PIV_KEY_9D, PIV_TAG_EXP, point, sizeof(point));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_REF_NOT_FOUND, swOf(n));
}

// PUT DATA of `len` bytes into obj, chained in blocks of 255 bytes.
static uint16_t putObject(uint32_t obj, const uint8_t* value, size_t len) {
    static uint8_t body[PIV_OBJECT_IO_MAX + 16];
    size_t bp = 0;
    const uint8_t tag[] = {static_cast<uint8_t>(obj >> 16), static_cast<uint8_t>(obj >> 8),
                           static_cast<uint8_t>(obj)};
    tlvWrite(body, sizeof(body), &bp, PIV_TAG_TAG_LIST, tag, sizeof(tag));
    tlvWrite(body, sizeof(body), &bp, PIV_TAG_DATA_OBJECT, value, len);
    int n = 0;
    for (size_t off = 0; off < bp;) {
        const size_t part = (bp - off > 255) ? 255 : bp - off;
        const bool last = off + part == bp;
        uint8_t apdu[5 + 255] = {static_cast<uint8_t>(last ? 0x00 : 0x10), 0xDB, 0x3F, 0xFF,
                                 static_cast<uint8_t>(part)};
        memcpy(apdu + 5, body + off, part);
        n = send(apdu, 5 + part);
        off += part;
        if (!last && swOf(n) != PIV_SW_OK) break;
    }
    return swOf(n);
}

// GET DATA of obj, draining GET RESPONSE; returns the SW, the value of 53 in out.
static uint16_t getObject(uint32_t obj, std::vector<uint8_t>* out) {
    uint8_t apdu[] = {0x00, 0xCB, 0x3F, 0xFF, 0x05, 0x5C, 0x03, static_cast<uint8_t>(obj >> 16),
                      static_cast<uint8_t>(obj >> 8), static_cast<uint8_t>(obj), 0x00};
    std::vector<uint8_t> all;
    int n = send(apdu, sizeof(apdu));
    while (true) {
        all.insert(all.end(), g_resp, g_resp + n - 2);
        if (g_resp[n - 2] != 0x61) break;
        uint8_t more[] = {0x00, 0xC0, 0x00, 0x00, 0x00};
        n = send(more, sizeof(more));
    }
    const uint8_t* v = nullptr; size_t vl = 0;
    if (out) out->clear();
    if (out && tlvFind(all.data(), all.size(), PIV_TAG_DATA_OBJECT, &v, &vl)) out->assign(v, v + vl);
    return swOf(n);
}

constexpr uint32_t kCert9A = 0x5FC105;
constexpr uint32_t kCert9C = 0x5FC10A;
constexpr uint32_t kAdminData = 0x5FFF00;

static void test_object_store_round_trip_and_limits() {
    doMgmtAuth();
    std::vector<uint8_t> cert(PIV_OBJECT_MAX);
    for (size_t i = 0; i < cert.size(); i++) cert[i] = static_cast<uint8_t>(i * 7);

    // Largest object: PUT and GET agree byte for byte.
    const uint32_t certs[] = {kCert9A, kCert9C, 0x5FC10B, 0x5FC101, 0x5FC10D, 0x5FC120};
    for (uint32_t obj : certs) {
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, putObject(obj, cert.data(), cert.size()));
        std::vector<uint8_t> back;
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, getObject(obj, &back));
        TEST_ASSERT_TRUE(back == cert);
    }
    // One byte more is refused and nothing is stored.
    std::vector<uint8_t> big(PIV_OBJECT_MAX + 1, 0x11);
    g_objects.clear();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_NO_SPACE, putObject(kCert9A, big.data(), big.size()));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_FILE_NOT_FOUND, getObject(kCert9A, nullptr));
    // Storage full.
    g_storeResult = PIV_SW_NO_SPACE;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_NO_SPACE, putObject(kCert9A, cert.data(), 10));
    g_storeResult = PIV_SW_OK;
    // Empty value deletes.
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, putObject(kCert9C, cert.data(), 10));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, putObject(kCert9C, nullptr, 0));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_FILE_NOT_FOUND, getObject(kCert9C, nullptr));
}

static void test_object_access_rules() {
    doMgmtAuth();
    const uint8_t printed[] = {0x88, 0x03, 0x89, 0x01, 0x42};
    const uint8_t admin[] = {0x80, 0x03, 0x81, 0x01, 0x02};
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, putObject(PIV_OBJ_PRINTED, printed, sizeof(printed)));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, putObject(kAdminData, admin, sizeof(admin)));
    // Printed information only after VERIFY, admin data always.
    std::vector<uint8_t> back;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, getObject(PIV_OBJ_PRINTED, &back));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, getObject(kAdminData, &back));
    TEST_ASSERT_EQUAL_INT(sizeof(admin), back.size());
    verifyPin();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, getObject(PIV_OBJ_PRINTED, &back));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(printed, back.data(), sizeof(printed));
    // CHUID and CCC: built until a host writes them, the written value
    // afterwards, built again once deleted. Discovery is read-only, unknown
    // objects are absent.
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, getObject(PIV_OBJ_CHUID, &back));
    TEST_ASSERT_EQUAL_HEX8(0x30, back[0]);  // FASC-N first
    const uint8_t chuid[] = {0x30, 0x01, 0x00, 0x34, 0x01, 0x07, 0xFE, 0x00};
    for (uint32_t obj : {PIV_OBJ_CHUID, PIV_OBJ_CCC}) {
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, putObject(obj, chuid, sizeof(chuid)));
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, getObject(obj, &back));
        TEST_ASSERT_EQUAL_INT(sizeof(chuid), back.size());
        TEST_ASSERT_EQUAL_HEX8_ARRAY(chuid, back.data(), sizeof(chuid));
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, putObject(obj, nullptr, 0));
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, getObject(obj, &back));
        TEST_ASSERT_NOT_EQUAL(sizeof(chuid), back.size());
    }
    const uint8_t disc[] = {0x7E, 0x00};
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, putObject(PIV_OBJ_DISCOVERY, disc, sizeof(disc)));
    // Any other tag from 5F0000 to 5FFFFF is an object of the host.
    for (uint32_t obj : {0x5F0000u, 0x5FC106u, 0x5FC10Cu, 0x5FFFFFu}) {
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_FILE_NOT_FOUND, getObject(obj, nullptr));
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, putObject(obj, admin, sizeof(admin)));
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, getObject(obj, &back));
        TEST_ASSERT_EQUAL_INT(sizeof(admin), back.size());
    }
    for (uint32_t obj : {0x5EFFFFu, 0x600000u}) {
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, putObject(obj, admin, sizeof(admin)));
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_FILE_NOT_FOUND, getObject(obj, nullptr));
    }
    // Biometric objects need the PIN as the printed information does.
    for (uint32_t obj : {PIV_OBJ_FINGERPRINTS, PIV_OBJ_FACIAL, PIV_OBJ_IRIS}) {
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, putObject(obj, admin, sizeof(admin)));
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, getObject(obj, &back));
        g_pinEpoch++;
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, getObject(obj, &back));
        verifyPin();
    }
    // Without management authentication nothing is written.
    g_applet->deselect();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, putObject(kAdminData, nullptr, 0));
}

static uint16_t setMgmtKey(uint8_t alg, uint8_t keyLen, uint8_t p2 = PIV_SET_MGMT_NO_TOUCH) {
    uint8_t apdu[5 + 3 + 32] = {0x00, 0xFF, PIV_SET_MGMT_P1, p2, static_cast<uint8_t>(3 + keyLen),
                                alg, PIV_KEY_9B, keyLen};
    memset(apdu + 8, 0x31, keyLen);
    return swOf(send(apdu, 8u + keyLen));
}

static void test_mgmt_key_algorithms() {
    // Factory default is 3DES: 8-byte witness and challenge; another P1 is refused.
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, mgmtAuthAs(PIV_ALG_AES256));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, mgmtAuthAs(PIV_ALG_ECC_P256));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, mgmtAuthAs(PIV_ALG_TDES));

    // SET MANAGEMENT KEY: P1-P2 FF FF or FF FE (touch), supported
    // algorithms with their exact key length.
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_INCORRECT_P1P2, setMgmtKey(PIV_ALG_AES256, 32, 0xFD));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, setMgmtKey(PIV_ALG_AES192, 32));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, setMgmtKey(0x0B, 24));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, setMgmtKey(PIV_ALG_AES256, 24));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, setMgmtKey(PIV_ALG_TDES, 16));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, setMgmtKey(PIV_ALG_AES256, 32));
    TEST_ASSERT_EQUAL_HEX8(PIV_ALG_AES256, g_fake.state.mgmt_alg);

    // A new session authenticates with the new algorithm and its 16-byte block.
    g_applet->deselect();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, mgmtAuthAs(PIV_ALG_TDES));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, mgmtAuthAs(PIV_ALG_AES256));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, setMgmtKey(PIV_ALG_AES192, 24));
    g_applet->deselect();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, mgmtAuthAs(PIV_ALG_AES192));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, setMgmtKey(PIV_ALG_AES128, 16));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, setMgmtKey(PIV_ALG_TDES, 24));

    // GET METADATA 9B: algorithm, policy pair and the default flag.
    uint8_t meta[] = {0x00, 0xF7, 0x00, PIV_KEY_9B, 0x00};
    int n = send(meta, sizeof(meta));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, swOf(n));
    const uint8_t* v = nullptr; size_t vl = 0;
    TEST_ASSERT_TRUE(tlvFind(g_resp, n - 2, 0x01, &v, &vl));
    TEST_ASSERT_EQUAL_HEX8(PIV_ALG_TDES, v[0]);
    TEST_ASSERT_TRUE(tlvFind(g_resp, n - 2, 0x02, &v, &vl));
    TEST_ASSERT_EQUAL_size_t(PIV_POLICY_LEN, vl);
    TEST_ASSERT_EQUAL_HEX8(PIV_TOUCH_POLICY_NEVER, v[PIV_POLICY_TOUCH]);
    TEST_ASSERT_TRUE(tlvFind(g_resp, n - 2, 0x05, &v, &vl));
    TEST_ASSERT_EQUAL_HEX8(0x00, v[0]);
}

static uint16_t verifyField(const uint8_t field[8], uint8_t len = 8, uint8_t p1 = 0x00) {
    uint8_t apdu[13] = {0x00, 0x20, p1, 0x80, len};
    memcpy(apdu + 5, field, len);
    return swOf(send(apdu, 5u + len));
}

static void test_verify_format_is_strict() {
    const uint8_t gap[8] = {'1', '2', '3', '4', 0xFF, '5', 0xFF, 0xFF};
    const uint8_t shortPin[8] = {'1', '2', '3', 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    const uint8_t letter[8] = {'1', '2', '3', '4', '5', 'a', 0xFF, 0xFF};
    const uint8_t zeroPad[8] = {'1', '2', '3', '4', '5', '6', 0x00, 0x00};
    const uint8_t ok[8] = {'1', '2', '3', '4', '5', '6', 0xFF, 0xFF};
    const uint8_t wrong[8] = {'9', '9', '9', '9', '9', '9', 0xFF, 0xFF};
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, verifyField(gap));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, verifyField(shortPin));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, verifyField(letter));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, verifyField(zeroPad));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_WRONG_LENGTH, verifyField(ok, 7));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_INCORRECT_P1P2, verifyField(ok, 8, 0x01));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, verifyField(ok));
    // A wrong PIN ends the verified state.
    TEST_ASSERT_EQUAL_HEX16(0x63C2, verifyField(wrong));
    uint8_t query[] = {0x00, 0x20, 0x00, 0x80};
    TEST_ASSERT_EQUAL_HEX16(0x63C2, swOf(send(query, sizeof(query))));
}

static void test_pin_always_allows_one_key_operation() {
    doMgmtAuth();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generateKey(PIV_KEY_9C));  // default: always
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generateKey(PIV_KEY_9A));  // default: once
    verifyPin();
    // Reads and the management key authentication leave it to the key: ykman 6
    // reads the metadata between VERIFY and the signature.
    uint8_t chuid[] = {0x00, 0xCB, 0x3F, 0xFF, 0x05, 0x5C, 0x03, 0x5F, 0xC1, 0x02, 0x00};
    send(chuid, sizeof(chuid));
    const uint8_t metadata9c[] = {0x00, 0xF7, 0x00, PIV_KEY_9C, 0x00};
    send(metadata9c, sizeof(metadata9c));
    doMgmtAuth();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, signWith(PIV_KEY_9C));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, signWith(PIV_KEY_9C));
    // The session PIN for once-keys stays, and such a key uses it up too.
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, signWith(PIV_KEY_9A));
    verifyPin();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, signWith(PIV_KEY_9A));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, signWith(PIV_KEY_9C));
    // Logout, a wrong PIN, a new session and a PIN change elsewhere end it.
    const uint8_t logout[] = {0x00, 0x20, 0xFF, 0x80};
    const uint8_t wrong[] = {0x00, 0x20, 0x00, 0x80, 0x08, '9', '9', '9', '9', '9', '9', 0xFF, 0xFF};
    verifyPin();
    send(logout, sizeof(logout));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, signWith(PIV_KEY_9C));
    verifyPin();
    send(wrong, sizeof(wrong));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, signWith(PIV_KEY_9C));
    verifyPin();
    sendSelect(kPivAid, sizeof(kPivAid));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, signWith(PIV_KEY_9C));
    verifyPin();
    g_pinEpoch++;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, signWith(PIV_KEY_9C));
}

// CHANGE REFERENCE DATA on the PIN: current || new, 8-byte fields.
static uint16_t changeReference(const char* current, const char* next, uint8_t p2 = PIV_KEY_PIN,
                                uint8_t lc = 2 * PIV_PIN_FIELD_LEN) {
    uint8_t apdu[5 + 2 * PIV_PIN_FIELD_LEN] = {0x00, 0x24, 0x00, p2, lc};
    memset(apdu + 5, PIV_PIN_PAD, 2 * PIV_PIN_FIELD_LEN);
    memcpy(apdu + 5, current, strlen(current));
    memcpy(apdu + 5 + PIV_PIN_FIELD_LEN, next, strlen(next));
    return swOf(send(apdu, 5u + lc));
}

static void test_change_reference_data() {
    // The badge PIN changes; the new PIN verifies, the old one no longer does.
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, changeReference("123456", "24680"));
    TEST_ASSERT_EQUAL_STRING("24680", g_fake.pin.c_str());
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, verifyField(reinterpret_cast<const uint8_t*>("24680\xFF\xFF\xFF")));
    // Wrong current PIN: one retry consumed, verified state gone.
    TEST_ASSERT_EQUAL_HEX16(0x63C2, changeReference("123456", "13579"));
    uint8_t query[] = {0x00, 0x20, 0x00, 0x80};
    TEST_ASSERT_EQUAL_HEX16(0x63C2, swOf(send(query, sizeof(query))));
    // New PIN the badge refuses (duress PIN, too short): 6985, no retry consumed.
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_CONDITIONS, changeReference("24680", "4711"));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_CONDITIONS, changeReference("24680", "12"));
    TEST_ASSERT_EQUAL_UINT8(2, g_fake.retries);
    // Malformed current PIN, wrong length, wrong reference, wrong P1.
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, changeReference("12a456", "13579"));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_WRONG_LENGTH, changeReference("24680", "13579", PIV_KEY_PIN, 15));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_REF_NOT_FOUND, changeReference("24680", "13579", PIV_KEY_9A));
    const uint8_t p1[] = {0x00, 0x24, 0x01, 0x80, 0x00};
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_INCORRECT_P1P2, swOf(send(p1, sizeof(p1))));
    TEST_ASSERT_EQUAL_UINT8(2, g_fake.retries);
    // Blocked PIN input: refused before any comparison.
    g_fake.blocked = true;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_AUTH_BLOCKED, changeReference("24680", "13579"));
    TEST_ASSERT_EQUAL_STRING("24680", g_fake.pin.c_str());
}

static int metadata(uint8_t ref) {
    const uint8_t apdu[] = {0x00, 0xF7, 0x00, ref, 0x00, 0x00, 0x00};  // extended, Le: any
    return send(apdu, sizeof(apdu));
}

static void test_metadata_from_key_table() {
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_REF_NOT_FOUND, swOf(metadata(PIV_KEY_9A)));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_REF_NOT_FOUND, swOf(metadata(PIV_KEY_RETIRED_FIRST + PIV_RETIRED_KEYS)));

    doMgmtAuth();
    const uint8_t k = PIV_KEY_RETIRED_FIRST + PIV_RETIRED_KEYS - 1;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generateKey(k, PIV_PIN_POLICY_ALWAYS));
    int n = metadata(k);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, swOf(n));
    const uint8_t* v = nullptr; size_t vl = 0;
    TEST_ASSERT_TRUE(tlvFind(g_resp, n - 2, PIV_META_ALGORITHM, &v, &vl));
    TEST_ASSERT_EQUAL_HEX8(PIV_ALG_ECC_P256, v[0]);
    TEST_ASSERT_TRUE(tlvFind(g_resp, n - 2, PIV_META_POLICY, &v, &vl));
    const uint8_t policy[] = {PIV_PIN_POLICY_ALWAYS, PIV_TOUCH_POLICY_NEVER};
    TEST_ASSERT_EQUAL_HEX8_ARRAY(policy, v, sizeof(policy));
    TEST_ASSERT_TRUE(tlvFind(g_resp, n - 2, PIV_META_ORIGIN, &v, &vl));
    TEST_ASSERT_EQUAL_HEX8(PIV_ORIGIN_GENERATED, v[0]);
    TEST_ASSERT_TRUE(tlvFind(g_resp, n - 2, PIV_META_PUBLIC_KEY, &v, &vl));
    const uint8_t* point = nullptr; size_t pl = 0;
    TEST_ASSERT_TRUE(tlvFind(v, vl, PIV_TAG_PUBKEY_POINT, &point, &pl));
    TEST_ASSERT_EQUAL_size_t(65, pl);
    TEST_ASSERT_EQUAL_HEX8(0x04, point[0]);

    // 9E generated without a policy reports its slot default (never).
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generateKey(PIV_KEY_9E));
    n = metadata(PIV_KEY_9E);
    TEST_ASSERT_TRUE(tlvFind(g_resp, n - 2, PIV_META_POLICY, &v, &vl));
    TEST_ASSERT_EQUAL_HEX8(PIV_PIN_POLICY_NEVER, v[PIV_POLICY_PIN]);

    // PIN: not a factory default, retries total and remaining.
    g_fake.retries = 2;
    n = metadata(PIV_KEY_PIN);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, swOf(n));
    TEST_ASSERT_TRUE(tlvFind(g_resp, n - 2, PIV_META_IS_DEFAULT, &v, &vl));
    TEST_ASSERT_EQUAL_HEX8(0x00, v[0]);
    TEST_ASSERT_TRUE(tlvFind(g_resp, n - 2, PIV_META_RETRIES, &v, &vl));
    const uint8_t retries[] = {3, 2};
    TEST_ASSERT_EQUAL_HEX8_ARRAY(retries, v, sizeof(retries));
}

static void test_touch_policies() {
    doMgmtAuth();
    const uint8_t k = PIV_KEY_RETIRED_FIRST;
    // Always: every operation asks, a declined touch refuses it.
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generateKey(k, PIV_PIN_POLICY_NEVER, PIV_TOUCH_POLICY_ALWAYS));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, signWith(k));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, signWith(k));
    TEST_ASSERT_EQUAL_INT(2, g_fake.touchCalls);
    TEST_ASSERT_EQUAL(PIV_TOUCH_KEY, g_fake.touchReason);
    TEST_ASSERT_EQUAL_HEX8(k, g_fake.touchKey);
    TEST_ASSERT_FALSE(g_fake.touchCached);
    g_fake.touchAnswer = false;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, signWith(k));
    uint8_t point[65]; point[0] = 0x04; memset(point + 1, 0x11, 64);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS,
                            swOf(authenticate(k, PIV_TAG_EXP, point, sizeof(point))));
    // The touch comes after the PIN check: no prompt while the PIN is missing.
    g_fake.touchAnswer = true;
    g_fake.touchCalls = 0;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generateKey(k, PIV_PIN_POLICY_ONCE, PIV_TOUCH_POLICY_CACHED));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, signWith(k));
    TEST_ASSERT_EQUAL_INT(0, g_fake.touchCalls);
    // Cached: the backend decides from its cache.
    verifyPin();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, signWith(k));
    TEST_ASSERT_TRUE(g_fake.touchCached);
    // Never: no prompt. Metadata reports the stored touch policy.
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generateKey(PIV_KEY_9E));
    g_fake.touchCalls = 0;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, signWith(PIV_KEY_9E));
    TEST_ASSERT_EQUAL_INT(0, g_fake.touchCalls);
    int n = metadata(k);
    const uint8_t* v = nullptr; size_t vl = 0;
    TEST_ASSERT_TRUE(tlvFind(g_resp, n - 2, PIV_META_POLICY, &v, &vl));
    TEST_ASSERT_EQUAL_HEX8(PIV_TOUCH_POLICY_CACHED, v[PIV_POLICY_TOUCH]);
}

static void test_management_key_with_touch() {
    doMgmtAuth();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, setMgmtKey(PIV_ALG_AES256, 32, PIV_SET_MGMT_TOUCH));
    int n = metadata(PIV_KEY_9B);
    const uint8_t* v = nullptr; size_t vl = 0;
    TEST_ASSERT_TRUE(tlvFind(g_resp, n - 2, PIV_META_POLICY, &v, &vl));
    TEST_ASSERT_EQUAL_HEX8(PIV_TOUCH_POLICY_ALWAYS, v[PIV_POLICY_TOUCH]);
    // Authentication asks for the touch and fails without it.
    g_applet->deselect();
    g_fake.touchAnswer = false;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, mgmtAuthAs(PIV_ALG_AES256));
    TEST_ASSERT_EQUAL(PIV_TOUCH_MGMT, g_fake.touchReason);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, generateKey(PIV_KEY_9A));
    g_fake.touchAnswer = true;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, mgmtAuthAs(PIV_ALG_AES256));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generateKey(PIV_KEY_9A));
    // FF FF clears the touch requirement.
    g_fake.touchCalls = 0;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, setMgmtKey(PIV_ALG_AES256, 32));
    g_applet->deselect();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, mgmtAuthAs(PIV_ALG_AES256));
    TEST_ASSERT_EQUAL_INT(0, g_fake.touchCalls);
}

// What `ykman piv info` reads besides keys and objects: PIN and PUK metadata,
// 6A88 for every reference without a key, compressed certificates as written.
static void test_ykman_info_surface() {
    int n = metadata(PIV_KEY_PUK);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, swOf(n));
    const uint8_t* v = nullptr; size_t vl = 0;
    TEST_ASSERT_TRUE(tlvFind(g_resp, n - 2, PIV_META_IS_DEFAULT, &v, &vl));
    TEST_ASSERT_EQUAL_HEX8(0x00, v[0]);
    TEST_ASSERT_TRUE(tlvFind(g_resp, n - 2, PIV_META_RETRIES, &v, &vl));
    const uint8_t blocked[] = {3, 0};
    TEST_ASSERT_EQUAL_HEX8_ARRAY(blocked, v, sizeof(blocked));
    // Bio (96), attestation (F9), empty and missing slots.
    const uint8_t refs[] = {0x96, 0xF9, PIV_KEY_9A, PIV_KEY_9C, PIV_KEY_9D, PIV_KEY_9E,
                            PIV_KEY_RETIRED_FIRST, 0x95};
    for (uint8_t ref : refs) TEST_ASSERT_EQUAL_HEX16(PIV_SW_REF_NOT_FOUND, swOf(metadata(ref)));
    // gzip certificate: 70 <compressed> 71 01 01 FE 00 comes back byte for byte.
    doMgmtAuth();
    const uint8_t gz[] = {0x70, 0x04, 0x1F, 0x8B, 0x08, 0x00, 0x71, 0x01, 0x01, 0xFE, 0x00};
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, putObject(kCert9A, gz, sizeof(gz)));
    std::vector<uint8_t> back;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, getObject(kCert9A, &back));
    TEST_ASSERT_EQUAL_INT(sizeof(gz), back.size());
    TEST_ASSERT_EQUAL_HEX8_ARRAY(gz, back.data(), sizeof(gz));
}

using Bytes = std::vector<uint8_t>;

static void addTlv(Bytes* out, uint32_t tag, const Bytes& value) {
    Bytes element(value.size() + 8);
    size_t n = 0;
    TEST_ASSERT_TRUE(tlvWrite(element.data(), element.size(), &n, tag, value.data(), value.size()));
    out->insert(out->end(), element.begin(), element.begin() + n);
}

// Sends data in chained blocks of 255 bytes; returns the length of the last answer.
static int sendChained(uint8_t ins, uint8_t p1, uint8_t p2, const Bytes& data) {
    int n = 0;
    size_t off = 0;
    do {
        const size_t part = data.size() - off > 255 ? 255 : data.size() - off;
        const bool last = off + part == data.size();
        Bytes apdu = {static_cast<uint8_t>(last ? 0x00 : 0x10), ins, p1, p2, static_cast<uint8_t>(part)};
        apdu.insert(apdu.end(), data.begin() + off, data.begin() + off + part);
        n = send(apdu.data(), apdu.size());
        if (!last && swOf(n) != PIV_SW_OK) return n;
        off += part;
    } while (off < data.size());
    return n;
}

static uint16_t importData(uint8_t keyRef, uint8_t alg, const Bytes& data) {
    return swOf(sendChained(PIV_INS_IMPORT_KEY, alg, keyRef, data));
}

// The private key of an IMPORT KEY command: one part, or p, q, dp, dq, qinv.
static Bytes privateKey(uint8_t alg, uint8_t fill = 0x11) {
    Bytes data;
    if (const size_t rsa = pivRsaLen(alg)) {
        for (uint8_t i = 0; i < PIV_RSA_PARTS; i++) addTlv(&data, PIV_TAG_RSA_P + i, Bytes(rsa / 2, fill + i));
        return data;
    }
    const uint32_t tag = alg == PIV_ALG_ED25519 ? 0x07 : alg == PIV_ALG_X25519 ? 0x08 : 0x06;
    addTlv(&data, tag, Bytes(pivEccKeyLen(alg), fill));
    return data;
}

static const uint8_t kAlgorithms[] = {PIV_ALG_RSA1024,  PIV_ALG_RSA2048, PIV_ALG_RSA3072, PIV_ALG_RSA4096,
                                      PIV_ALG_ECC_P256, PIV_ALG_ECC_P384, PIV_ALG_ED25519, PIV_ALG_X25519};

static void test_import_every_algorithm() {
    const uint8_t k = PIV_KEY_9D;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, importData(k, PIV_ALG_ECC_P256, privateKey(PIV_ALG_ECC_P256)));
    doMgmtAuth();
    for (uint8_t alg : kAlgorithms) {
        Bytes data = privateKey(alg);
        addTlv(&data, PIV_TAG_PIN_POLICY, {PIV_PIN_POLICY_NEVER});
        addTlv(&data, PIV_TAG_TOUCH_POLICY, {PIV_TOUCH_POLICY_CACHED});
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, importData(k, alg, data));
        // The backend gets each value once and whole, also over a command chain.
        const size_t rsa = pivRsaLen(alg);
        TEST_ASSERT_EQUAL_size_t(rsa ? PIV_RSA_PARTS : 1, g_fake.importParts.size());
        for (size_t i = 0; i < g_fake.importParts.size(); i++) {
            const Bytes expected(rsa ? rsa / 2 : pivEccKeyLen(alg), static_cast<uint8_t>(0x11 + i));
            TEST_ASSERT_TRUE(g_fake.importParts[i] == expected);
        }
        const int n = metadata(k);
        const uint8_t* v = nullptr; size_t vl = 0;
        TEST_ASSERT_TRUE(tlvFind(g_resp, n - 2, PIV_META_ALGORITHM, &v, &vl));
        TEST_ASSERT_EQUAL_HEX8(alg, v[0]);
        TEST_ASSERT_TRUE(tlvFind(g_resp, n - 2, PIV_META_ORIGIN, &v, &vl));
        TEST_ASSERT_EQUAL_HEX8(PIV_ORIGIN_IMPORTED, v[0]);
        const uint8_t policy[] = {PIV_PIN_POLICY_NEVER, PIV_TOUCH_POLICY_CACHED};
        TEST_ASSERT_TRUE(tlvFind(g_resp, n - 2, PIV_META_POLICY, &v, &vl));
        TEST_ASSERT_EQUAL_HEX8_ARRAY(policy, v, sizeof(policy));
    }
    // Without AA the slot default applies (9C: always).
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, importData(PIV_KEY_9C, PIV_ALG_ECC_P256, privateKey(PIV_ALG_ECC_P256)));
    TEST_ASSERT_EQUAL_HEX8(PIV_PIN_POLICY_ALWAYS, policyOf(PIV_KEY_9C)[PIV_POLICY_PIN]);
    // The badge names keys outside the secure element.
    TEST_ASSERT_EQUAL(FEEDBACK_OP_KEY_IMPORT, g_reports.back().op);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, importData(PIV_KEY_9C, PIV_ALG_RSA2048, privateKey(PIV_ALG_RSA2048)));
    TEST_ASSERT_EQUAL(FEEDBACK_OP_KEY_SOFTWARE, g_reports.back().op);
    TEST_ASSERT_EQUAL(FEEDBACK_OK, g_reports.back().result);
    g_fake.keyStatus = PIV_SW_NO_SPACE;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_NO_SPACE, importData(k, PIV_ALG_RSA2048, privateKey(PIV_ALG_RSA2048)));
    TEST_ASSERT_EQUAL(FEEDBACK_OP_KEY_IMPORT, g_reports.back().op);
    TEST_ASSERT_EQUAL(FEEDBACK_FAILED, g_reports.back().result);
}

static void test_import_refuses_malformed() {
    doMgmtAuth();
    const uint8_t k = PIV_KEY_9A;
    const Bytes good = privateKey(PIV_ALG_ECC_P256);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_WRONG_P1P2, importData(0x96, PIV_ALG_ECC_P256, good));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_WRONG_P1P2, importData(PIV_KEY_9B, PIV_ALG_ECC_P256, good));
    for (uint8_t alg : {0x00, 0x08, 0x12, 0xE2, 0xFF}) {
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, importData(k, alg, good));
    }
    // The attestation key signs certificates, which X25519 cannot.
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, importData(PIV_KEY_F9, PIV_ALG_X25519, privateKey(PIV_ALG_X25519)));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, importData(k, PIV_ALG_ECC_P256, {}));
    for (uint8_t alg : kAlgorithms) {
        const Bytes data = privateKey(alg);
        // A value of the wrong key type, every truncation, one part too long, one empty.
        const uint8_t other = pivRsaLen(alg) != 0 ? PIV_ALG_ECC_P256 : PIV_ALG_RSA2048;
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, importData(k, alg, privateKey(other)));
        for (size_t len = 0; len < data.size(); len += 1 + data.size() / 40) {
            TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, importData(k, alg, Bytes(data.begin(), data.begin() + len)));
        }
        Bytes badLengths;
        const uint32_t tag = data[0];
        const size_t len = pivRsaLen(alg) ? pivRsaLen(alg) / 2 : pivEccKeyLen(alg);
        for (size_t wrong : {size_t{0}, len + 1}) {
            badLengths.clear();
            addTlv(&badLengths, tag, Bytes(wrong, 0x11));
            if (pivRsaLen(alg) != 0) badLengths.insert(badLengths.end(), data.begin(), data.end());
            TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, importData(k, alg, badLengths));
        }
        // Policies out of range or with the wrong length.
        for (uint32_t policyTag : {PIV_TAG_PIN_POLICY, PIV_TAG_TOUCH_POLICY}) {
            for (const Bytes& value : {Bytes{0x04}, Bytes{}, Bytes{0x01, 0x01}}) {
                Bytes bad = data;
                addTlv(&bad, policyTag, value);
                TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, importData(k, alg, bad));
            }
        }
        Bytes zero = privateKey(alg, 0x00);  // the backend refuses the value
        if (pivRsaLen(alg) == 0) TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, importData(k, alg, zero));
    }
    TEST_ASSERT_TRUE(g_fake.keys.empty());
    // A chain longer than the largest object is refused and forgotten.
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_WRONG_LENGTH, importData(k, PIV_ALG_ECC_P256, Bytes(PIV_OBJECT_IO_MAX + 1, 0x06)));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, importData(k, PIV_ALG_ECC_P256, good));
}

static void test_generate_every_algorithm() {
    doMgmtAuth();
    for (uint8_t alg : kAlgorithms) {
        for (uint8_t ref : {PIV_KEY_9A, PIV_KEY_9D, 0x95}) {
            TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generateKey(ref, 0, 0, alg));
            // The answer 7F49 { public key } and tag 04 of the metadata agree.
            const Bytes answer(g_resp, g_resp + sizeof(g_resp));
            const uint8_t* generated = nullptr; size_t generatedLen = 0;
            TEST_ASSERT_TRUE(tlvFind(answer.data(), answer.size(), PIV_TAG_PUBKEY, &generated, &generatedLen));
            const int n = metadata(ref);
            const uint8_t* v = nullptr; size_t vl = 0;
            TEST_ASSERT_TRUE(tlvFind(g_resp, n - 2, PIV_META_PUBLIC_KEY, &v, &vl));
            TEST_ASSERT_EQUAL_size_t(generatedLen, vl);
            TEST_ASSERT_EQUAL_HEX8_ARRAY(generated, v, vl);
            uint8_t expected[PIV_PUBLIC_KEY_MAX];
            TEST_ASSERT_EQUAL_size_t(vl, fkPublic(ref, expected, sizeof(expected)));
            TEST_ASSERT_EQUAL_HEX8_ARRAY(expected, v, vl);
            TEST_ASSERT_EQUAL(g_fake.keys.at(ref).info.software ? FEEDBACK_OP_KEY_SOFTWARE : FEEDBACK_OP_KEY_CREATE,
                              g_reports.back().op);
        }
    }
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, generateKey(PIV_KEY_9A, 0, 0, 0x08));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, generateKey(PIV_KEY_F9, 0, 0, PIV_ALG_X25519));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generateKey(PIV_KEY_F9, 0, 0, PIV_ALG_ECC_P384));
    g_fake.keyStatus = PIV_SW_CONDITIONS;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_CONDITIONS, generateKey(PIV_KEY_9D, 0, 0, PIV_ALG_RSA2048));
}

static void test_private_operations() {
    const uint8_t k = PIV_KEY_9D;
    const Bytes data(600, 0x5A);
    const uint8_t* v = nullptr; size_t vl = 0;
    const auto result = [&](int n) {
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, swOf(n));
        const uint8_t* outer = nullptr; size_t outerLen = 0;
        TEST_ASSERT_TRUE(tlvFind(g_resp, n - 2, PIV_TAG_DYN_AUTH, &outer, &outerLen));
        TEST_ASSERT_TRUE(tlvFind(outer, outerLen, PIV_TAG_RESPONSE, &v, &vl));
    };
    // RSA: exactly one block of the modulus length, in and out.
    for (uint8_t alg : {PIV_ALG_RSA1024, PIV_ALG_RSA2048, PIV_ALG_RSA3072, PIV_ALG_RSA4096}) {
        putKey(k, alg, PIV_ORIGIN_GENERATED, PIV_PIN_POLICY_NEVER);
        const size_t len = pivRsaLen(alg);
        result(authenticate(k, PIV_TAG_CHALLENGE, data.data(), len, alg));
        TEST_ASSERT_EQUAL_size_t(len, vl);
        TEST_ASSERT_EQUAL_size_t(len, g_fake.signedInput.size());
        TEST_ASSERT_EQUAL(FEEDBACK_OP_DECRYPT, g_reports.back().op);
        for (size_t wrong : {len - 1, len + 1, size_t{32}}) {
            TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID,
                                    swOf(authenticate(k, PIV_TAG_CHALLENGE, data.data(), wrong, alg)));
        }
        // P1 names another algorithm than the key's; no key agreement with RSA.
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID,
                                swOf(authenticate(k, PIV_TAG_CHALLENGE, data.data(), len, PIV_ALG_ECC_P256)));
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, swOf(authenticate(k, PIV_TAG_EXP, data.data(), 65, alg)));
    }
    // ECDSA: a digest of any length becomes one of the scalar length.
    for (uint8_t alg : {PIV_ALG_ECC_P256, PIV_ALG_ECC_P384}) {
        putKey(k, alg, PIV_ORIGIN_GENERATED, PIV_PIN_POLICY_NEVER);
        const size_t scalar = pivEccKeyLen(alg);
        for (size_t len : {size_t{20}, size_t{32}, size_t{48}, size_t{64}}) {
            result(authenticate(k, PIV_TAG_CHALLENGE, data.data(), len, alg));
            TEST_ASSERT_EQUAL_HEX8(0x30, v[0]);
            Bytes expected(len < scalar ? scalar - len : 0, 0);
            expected.resize(scalar, 0x5A);
            TEST_ASSERT_TRUE(g_fake.signedInput == expected);
        }
        TEST_ASSERT_EQUAL(FEEDBACK_OP_SIGN, g_reports.back().op);
        result(authenticate(k, PIV_TAG_EXP, data.data(), 1 + 2 * scalar, alg));
        TEST_ASSERT_EQUAL_size_t(scalar, vl);
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, swOf(authenticate(k, PIV_TAG_EXP, data.data(), scalar, alg)));
    }
    // Ed25519: the whole message.
    putKey(k, PIV_ALG_ED25519, PIV_ORIGIN_GENERATED, PIV_PIN_POLICY_NEVER);
    result(authenticate(k, PIV_TAG_CHALLENGE, data.data(), data.size(), PIV_ALG_ED25519));
    TEST_ASSERT_EQUAL_size_t(64, vl);
    TEST_ASSERT_TRUE(g_fake.signedInput == data);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, swOf(authenticate(k, PIV_TAG_EXP, data.data(), 32, PIV_ALG_ED25519)));
    // X25519: key agreement only.
    putKey(k, PIV_ALG_X25519, PIV_ORIGIN_GENERATED, PIV_PIN_POLICY_NEVER);
    result(authenticate(k, PIV_TAG_EXP, data.data(), 32, PIV_ALG_X25519));
    TEST_ASSERT_EQUAL_size_t(32, vl);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID,
                            swOf(authenticate(k, PIV_TAG_CHALLENGE, data.data(), 32, PIV_ALG_X25519)));
    // The attestation key signs nothing a host hands in.
    putKey(PIV_KEY_F9);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_WRONG_P1P2, swOf(authenticate(PIV_KEY_F9, PIV_TAG_CHALLENGE, data.data(), 32)));
}

static uint16_t moveKey(uint8_t dst, uint8_t src) {
    const uint8_t apdu[] = {0x00, 0xF6, dst, src};
    return swOf(send(apdu, sizeof(apdu)));
}

static void test_move_and_delete_key() {
    putKey(PIV_KEY_9D, PIV_ALG_RSA2048, PIV_ORIGIN_IMPORTED, PIV_PIN_POLICY_ALWAYS, PIV_TOUCH_POLICY_CACHED);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, moveKey(0x95, PIV_KEY_9D));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, moveKey(PIV_MOVE_DELETE, PIV_KEY_9D));
    doMgmtAuth();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, moveKey(0x95, PIV_KEY_9D));
    assertReport(g_reports.size() - 1, FEEDBACK_OP_KEY_UPDATE, FEEDBACK_OK);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_REF_NOT_FOUND, swOf(metadata(PIV_KEY_9D)));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, swOf(metadata(0x95)));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_REF_NOT_FOUND, moveKey(0x82, PIV_KEY_9D));  // source empty
    putKey(PIV_KEY_9A);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, moveKey(PIV_KEY_9A, 0x95));  // destination occupied
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, moveKey(0x95, 0x95));
    // F9 can be deleted, not moved; other references are no key slots.
    putKey(PIV_KEY_F9);
    for (uint8_t bad : {0xF9, 0x96, 0x9B, 0x80}) {
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_WRONG_P1P2, moveKey(bad, 0x95));
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_WRONG_P1P2, moveKey(0x82, bad));
    }
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_WRONG_P1P2, moveKey(PIV_MOVE_DELETE, 0x96));
    // The backend refuses what the secure element cannot do.
    g_fake.keyStatus = PIV_SW_CONDITIONS;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_CONDITIONS, moveKey(0x82, PIV_KEY_9A));
    g_fake.keyStatus = PIV_SW_OK;
    for (uint8_t ref : {0x95, 0x9A, 0xF9}) {
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, moveKey(PIV_MOVE_DELETE, ref));
        assertReport(g_reports.size() - 1, FEEDBACK_OP_KEY_DELETE, FEEDBACK_OK);
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_REF_NOT_FOUND, moveKey(PIV_MOVE_DELETE, ref));
    }
    TEST_ASSERT_TRUE(g_fake.keys.empty());
}

static uint16_t resetCard() {
    const uint8_t apdu[] = {0x00, 0xFB, 0x00, 0x00};
    return swOf(send(apdu, sizeof(apdu)));
}

static void test_reset_needs_confirmation() {
    doMgmtAuth();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generateKey(PIV_KEY_9A));
    const uint8_t cert[] = {0x70, 0x01, 0x00};
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, putObject(kCert9A, cert, sizeof(cert)));
    // Refused confirmation: nothing erased, the session stays.
    g_fake.touchAnswer = false;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_CONDITIONS, resetCard());
    TEST_ASSERT_EQUAL(PIV_TOUCH_RESET, g_fake.touchReason);
    TEST_ASSERT_EQUAL_INT(0, g_fake.resets);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generateKey(PIV_KEY_9C));
    // Confirmed: erased, and the session starts over (no management key, no PIN).
    g_fake.touchAnswer = true;
    verifyPin();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, resetCard());
    TEST_ASSERT_EQUAL_INT(1, g_fake.resets);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_REF_NOT_FOUND, swOf(metadata(PIV_KEY_9A)));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_FILE_NOT_FOUND, getObject(kCert9A, nullptr));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, generateKey(PIV_KEY_9A));
    uint8_t query[] = {0x00, 0x20, 0x00, 0x80};
    TEST_ASSERT_EQUAL_HEX16(0x63C3, swOf(send(query, sizeof(query))));
}

static uint16_t resetRetry(const char* puk, const char* pin) {
    uint8_t apdu[5 + 2 * PIV_PIN_FIELD_LEN] = {0x00, 0x2C, 0x00, 0x80, 2 * PIV_PIN_FIELD_LEN};
    memset(apdu + 5, PIV_PIN_PAD, 2 * PIV_PIN_FIELD_LEN);
    memcpy(apdu + 5, puk, strlen(puk));
    memcpy(apdu + 5 + PIV_PIN_FIELD_LEN, pin, strlen(pin));
    return swOf(send(apdu, sizeof(apdu)));
}

static uint16_t setRetries(uint8_t pin, uint8_t puk) {
    const uint8_t apdu[] = {0x00, 0xFA, pin, puk};
    return swOf(send(apdu, sizeof(apdu)));
}

static uint16_t verifyText(const char* pin) {
    uint8_t field[PIV_PIN_FIELD_LEN];
    memset(field, PIV_PIN_PAD, sizeof(field));
    memcpy(field, pin, strlen(pin));
    return verifyField(field);
}

// The badge PIN has no PUK (blocked) and keeps its own attempt counters.
static void test_badge_pin_mode_has_no_puk() {
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_AUTH_BLOCKED, changeReference("12345678", "87654321", PIV_KEY_PUK));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_AUTH_BLOCKED, resetRetry("12345678", "654321"));
    TEST_ASSERT_EQUAL_STRING("123456", g_fake.pin.c_str());
    doMgmtAuth();
    verifyPin();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_CONDITIONS, setRetries(5, 5));
    TEST_ASSERT_EQUAL_UINT8(3, g_fake.retries);
}

// ykman piv reset sends the empty PIN until the PIN is blocked: no attempt of
// the badge PIN is used, and the badge shows nothing.
static void test_empty_pin_spares_the_badge_pin() {
    verifyPin();
    g_reports.clear();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_AUTH_BLOCKED, verifyText(""));
    TEST_ASSERT_EQUAL_UINT8(3, g_fake.retries);
    TEST_ASSERT_TRUE(g_reports.empty());
    // It ends the verified PIN as any other refused one.
    const uint8_t query[] = {0x00, 0x20, 0x00, 0x80};
    TEST_ASSERT_EQUAL_HEX16(0x63C3, swOf(send(query, sizeof(query))));
}

static void assertPinMetadata(uint8_t ref, bool isDefault, uint8_t total, uint8_t remaining) {
    const int n = metadata(ref);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, swOf(n));
    const uint8_t expected[] = {PIV_META_IS_DEFAULT, 1, isDefault, PIV_META_RETRIES, 2, total, remaining};
    TEST_ASSERT_EQUAL_INT(sizeof(expected) + 2, n);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(expected, g_resp, sizeof(expected));
}

static void test_own_pin_and_puk() {
    g_fake.ownPin = true;
    fkOwnFactory(3, 3);
    assertPinMetadata(PIV_KEY_PIN, true, 3, 3);
    assertPinMetadata(PIV_KEY_PUK, true, 3, 3);

    // Any bytes, not only digits. A new value has 6 to 8 of them.
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, changeReference("123456", "pass w0"));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, verifyText("pass w0"));
    assertPinMetadata(PIV_KEY_PIN, false, 3, 3);
    for (const char* bad : {"", "12345", "12\xFF""4567"}) {
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_CONDITIONS, changeReference("pass w0", bad));
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_CONDITIONS, resetRetry("12345678", bad));
    }
    assertPinMetadata(PIV_KEY_PIN, false, 3, 3);
    assertPinMetadata(PIV_KEY_PUK, true, 3, 3);

    // Wrong, short and empty PINs count until the PIN is blocked, then nothing is compared.
    TEST_ASSERT_EQUAL_HEX16(0x63C2, verifyText("123456"));
    TEST_ASSERT_EQUAL_HEX16(0x63C1, verifyText("1"));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_AUTH_BLOCKED, verifyText(""));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_AUTH_BLOCKED, verifyText("pass w0"));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_AUTH_BLOCKED, changeReference("pass w0", "abcdefgh"));

    // The PUK sets a new PIN with all attempts; a wrong PUK counts.
    TEST_ASSERT_EQUAL_HEX16(0x63C2, resetRetry("00000000", "654321"));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, resetRetry("12345678", "654321"));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, verifyText("654321"));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, changeReference("12345678", "puk-puk", PIV_KEY_PUK));
    assertPinMetadata(PIV_KEY_PUK, false, 3, 3);
    for (uint16_t expected : {0x63C2, 0x63C1, 0x6983, 0x6983}) {
        TEST_ASSERT_EQUAL_HEX16(expected, changeReference("12345678", "abcdefgh", PIV_KEY_PUK));
    }
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_AUTH_BLOCKED, resetRetry("puk-puk", "654321"));

    // ykman piv reset: empty PUK and empty new PIN until the PUK is blocked.
    fkOwnFactory(3, 3);
    for (uint16_t expected : {0x63C2, 0x63C1, 0x6983}) TEST_ASSERT_EQUAL_HEX16(expected, resetRetry("", ""));

    // Nothing of this touched the badge PIN.
    TEST_ASSERT_EQUAL_UINT8(3, g_fake.retries);
    TEST_ASSERT_EQUAL_STRING("123456", g_fake.pin.c_str());

    // P1, P2 and length.
    const uint8_t p1[] = {0x00, 0x2C, 0x01, 0x80};
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_INCORRECT_P1P2, swOf(send(p1, sizeof(p1))));
    const uint8_t p2[] = {0x00, 0x2C, 0x00, 0x81};
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_REF_NOT_FOUND, swOf(send(p2, sizeof(p2))));
    const uint8_t shortData[] = {0x00, 0x2C, 0x00, 0x80, 0x01, 0x31};
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_WRONG_LENGTH, swOf(send(shortData, sizeof(shortData))));
}

static void test_set_pin_retries() {
    g_fake.ownPin = true;
    fkOwnFactory(3, 3);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, changeReference("123456", "654321"));
    // Needs the management key and the PIN.
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, setRetries(20, 4));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, verifyText("654321"));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, setRetries(20, 4));
    doMgmtAuth();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_INCORRECT_P1P2, setRetries(0, 4));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, setRetries(20, 4));
    // Both are factory values again, and the old verification is gone.
    assertPinMetadata(PIV_KEY_PIN, true, 20, 20);
    assertPinMetadata(PIV_KEY_PUK, true, 4, 4);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, setRetries(5, 5));
    // The status word counts to 15 at most, the metadata tell the number.
    TEST_ASSERT_EQUAL_HEX16(0x63CF, verifyText("654321"));
    assertPinMetadata(PIV_KEY_PIN, true, 20, 19);
    // No PUK attempts: the PUK is blocked.
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, verifyText("123456"));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, setRetries(3, 0));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_AUTH_BLOCKED, resetRetry("12345678", "654321"));
}

// --- attestation --------------------------------------------------------------

// ATTEST through GET RESPONSE; empty with the status word in *status.
static Bytes attest(uint8_t ref, uint16_t* status) {
    const uint8_t apdu[] = {0x00, 0xF9, ref, 0x00, 0x00};
    int n = send(apdu, sizeof(apdu));
    Bytes out(g_resp, g_resp + n - 2);
    while (g_resp[n - 2] == 0x61) {
        const uint8_t more[] = {0x00, 0xC0, 0x00, 0x00, 0x00};
        n = send(more, sizeof(more));
        out.insert(out.end(), g_resp, g_resp + n - 2);
    }
    *status = swOf(n);
    return out;
}

static bool contains(const Bytes& haystack, const Bytes& needle) {
    return std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end()) != haystack.end();
}

static Bytes text(const char* t) { return Bytes(t, t + strlen(t)); }

// Certificate in the object 5FFF01.
static Bytes authorityCertificate() {
    Bytes object;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, getObject(PIV_OBJ_ATTESTATION, &object));
    const uint8_t* v = nullptr; size_t vl = 0;
    TEST_ASSERT_TRUE(tlvFind(object.data(), object.size(), 0x70, &v, &vl));
    return Bytes(v, v + vl);
}

static void test_attestation_certificate() {
    uint16_t status = 0;
    TEST_ASSERT_TRUE(attest(PIV_KEY_9A, &status).empty());
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_REF_NOT_FOUND, status);
    TEST_ASSERT_FALSE(g_fake.keys.count(PIV_KEY_F9));
    putKey(PIV_KEY_9C, PIV_ALG_ECC_P256, PIV_ORIGIN_IMPORTED);
    TEST_ASSERT_TRUE(attest(PIV_KEY_9C, &status).empty());
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, status);
    attest(PIV_KEY_F9, &status);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_WRONG_P1P2, status);

    for (uint8_t alg : kAlgorithms) {
        putKey(0x8A, alg, PIV_ORIGIN_GENERATED, PIV_PIN_POLICY_DEFAULT, PIV_TOUCH_POLICY_CACHED);
        const Bytes cert = attest(0x8A, &status);
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, status);
        // Issuer and subject name the badge, the subject also the slot.
        const Bytes authority = authorityCertificate();
        cdc::x509::View leaf, ca;
        TEST_ASSERT_TRUE(cdc::x509::parse(cert.data(), cert.size(), &leaf));
        TEST_ASSERT_TRUE(cdc::x509::parse(authority.data(), authority.size(), &ca));
        TEST_ASSERT_TRUE(contains(cert, Bytes(ca.subject.data, ca.subject.data + ca.subject.len)));
        TEST_ASSERT_TRUE(contains(cert, text("CDC Badge PIV Attestation 8a")));
        TEST_ASSERT_FALSE(contains(cert, text("Yubi")) || contains(authority, text("Yubi")));
        // The attested public key, version, serial and policies.
        uint8_t tlv[PIV_PUBLIC_KEY_MAX];
        const size_t tlvLen = fkPublic(0x8A, tlv, sizeof(tlv));
        const uint8_t* key = nullptr; size_t keyLen = 0;
        TEST_ASSERT_TRUE(tlvFind(tlv, tlvLen, pivRsaLen(alg) ? PIV_TAG_RSA_MODULUS : PIV_TAG_PUBKEY_POINT, &key, &keyLen));
        TEST_ASSERT_TRUE(contains(Bytes(leaf.publicKeyInfo.data, leaf.publicKeyInfo.data + leaf.publicKeyInfo.len),
                                  Bytes(key, key + keyLen)));
        const Bytes oid = {0x06, 0x0A, 0x2B, 0x06, 0x01, 0x04, 0x01, 0x82, 0xC4, 0x0A, 0x03};
        const Bytes values[] = {
            {0x03, 0x04, 0x03, PIV_VERSION_MAJOR, PIV_VERSION_MINOR, PIV_VERSION_PATCH},
            {0x07, 0x04, 0x06, 0x02, 0x04, 0x01, 0x23, 0x45, 0x67},
            {0x08, 0x04, 0x02, PIV_PIN_POLICY_ONCE, PIV_TOUCH_POLICY_CACHED},
            {0x09, 0x04, 0x01, 0x00}};
        for (const Bytes& value : values) {
            Bytes extension = oid;
            extension.insert(extension.end(), value.begin(), value.end());
            TEST_ASSERT_TRUE(contains(cert, extension));
        }
    }
}

// The badge makes key and certificate once, also when a host reads the object first.
static void test_attestation_authority_at_first_need() {
    const Bytes made = authorityCertificate();
    TEST_ASSERT_EQUAL_HEX8(PIV_ALG_ECC_P256, g_fake.keys.at(PIV_KEY_F9).info.alg);
    putKey(PIV_KEY_9A);
    uint16_t status = 0;
    const uint8_t mark = g_fake.keys.at(PIV_KEY_F9).mark;
    attest(PIV_KEY_9A, &status);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, status);
    TEST_ASSERT_EQUAL_HEX8(mark, g_fake.keys.at(PIV_KEY_F9).mark);
    TEST_ASSERT_TRUE(made == authorityCertificate());
    // A key generated on the badge gets a certificate of its own.
    doMgmtAuth();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generateKey(PIV_KEY_F9, 0, 0, PIV_ALG_RSA2048));
    attest(PIV_KEY_9A, &status);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, status);
    TEST_ASSERT_FALSE(made == authorityCertificate());
    // RSA signs 00 01 FF .. 00 DigestInfo.
    TEST_ASSERT_EQUAL_size_t(256, g_fake.signedInput.size());
    const uint8_t start[] = {0x00, 0x01, 0xFF};
    TEST_ASSERT_EQUAL_HEX8_ARRAY(start, g_fake.signedInput.data(), sizeof(start));
    TEST_ASSERT_EQUAL_HEX8(0x00, g_fake.signedInput[256 - 52]);
    TEST_ASSERT_EQUAL_HEX8(0x30, g_fake.signedInput[256 - 51]);
    // No key store: no attestation, and no object.
    g_fake.keys.erase(PIV_KEY_F9);
    g_objects.clear();
    g_fake.keyStatus = PIV_SW_CONDITIONS;
    attest(PIV_KEY_9A, &status);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_CONDITIONS, status);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_FILE_NOT_FOUND, getObject(PIV_OBJ_ATTESTATION, nullptr));
}

// An imported attestation key works with its imported certificate only.
static void test_attestation_with_imported_authority() {
    // Any certificate of the imported key; here one the badge made for a generated key.
    putKey(PIV_KEY_F9, PIV_ALG_ECC_P384);
    Bytes object;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, getObject(PIV_OBJ_ATTESTATION, &object));
    const FakeKey certified = g_fake.keys.at(PIV_KEY_F9);
    g_objects.clear();

    putKey(PIV_KEY_9A);
    doMgmtAuth();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, importData(PIV_KEY_F9, PIV_ALG_ECC_P384, privateKey(PIV_ALG_ECC_P384)));
    uint16_t status = 0;
    attest(PIV_KEY_9A, &status);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_CONDITIONS, status);  // no certificate
    TEST_ASSERT_TRUE(g_objects.empty());
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, putObject(PIV_OBJ_ATTESTATION, object.data(), object.size()));
    attest(PIV_KEY_9A, &status);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_CONDITIONS, status);  // certificate of another key
    TEST_ASSERT_TRUE(g_objects.at(PIV_OBJ_ATTESTATION) == object);
    g_fake.keys.at(PIV_KEY_F9).mark = certified.mark;
    attest(PIV_KEY_9A, &status);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, status);

    // Malformed or compressed certificate objects: refused, never read past the end.
    for (size_t len = 0; len < object.size() - 5; len += 7) {
        g_objects[PIV_OBJ_ATTESTATION] = Bytes(object.begin(), object.begin() + len);
        attest(PIV_KEY_9A, &status);
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_CONDITIONS, status);
    }
    Bytes compressed = object;
    compressed[object.size() - 3] = 0x01;  // 71 01 <01> FE 00
    g_objects[PIV_OBJ_ATTESTATION] = compressed;
    attest(PIV_KEY_9A, &status);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_CONDITIONS, status);
}

// --- age-plugin-yubikey 0.6.0 replay ----------------------------------------
// APDUs as age-plugin-yubikey 0.6.0 (yubikey.rs 0.9.0-rc.0) sends them: short
// APDUs without Le (empty data as Lc 00), chaining in 255-byte blocks, GET
// RESPONSE on 61xx. Flows: --generate --type tag --slot 1, --list, decrypt.

static std::vector<uint8_t> hexBytes(const char* h) {
    std::vector<uint8_t> out;
    for (const char* p = h; *p;) {
        if (*p == ' ') { p++; continue; }
        unsigned v = 0;
        sscanf(p, "%2x", &v);
        out.push_back(static_cast<uint8_t>(v));
        p += 2;
    }
    return out;
}

// One plugin transmit: chains the data, drains 61xx. Returns the SW, data in out.
static uint16_t plugin(uint8_t ins, uint8_t p1, uint8_t p2, const std::vector<uint8_t>& data,
                       std::vector<uint8_t>* out = nullptr) {
    size_t off = 0;
    int n = 0;
    do {
        const size_t part = data.size() - off > 255 ? 255 : data.size() - off;
        const bool last = off + part == data.size();
        std::vector<uint8_t> apdu = {static_cast<uint8_t>(last ? 0x00 : 0x10), ins, p1, p2,
                                     static_cast<uint8_t>(part)};
        apdu.insert(apdu.end(), data.begin() + off, data.begin() + off + part);
        n = send(apdu.data(), apdu.size());
        off += part;
        if (!last && swOf(n) != PIV_SW_OK) return swOf(n);
    } while (off < data.size());
    std::vector<uint8_t> all(g_resp, g_resp + n - 2);
    while (g_resp[n - 2] == 0x61) {
        const uint8_t more[] = {0x00, 0xC0, 0x00, 0x00, 0x00};
        n = send(more, sizeof(more));
        all.insert(all.end(), g_resp, g_resp + n - 2);
    }
    if (out) *out = all;
    return swOf(n);
}

static uint16_t pluginGetObject(uint32_t obj, std::vector<uint8_t>* out = nullptr) {
    const std::vector<uint8_t> tag = {0x5C, 0x03, static_cast<uint8_t>(obj >> 16),
                                      static_cast<uint8_t>(obj >> 8), static_cast<uint8_t>(obj)};
    return plugin(0xCB, 0x3F, 0xFF, tag, out);
}

// YubiKey::open: SELECT with the 5-byte RID, GET VERSION, GET SERIAL.
static void pluginOpen() {
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, plugin(0xA4, 0x04, 0x00, hexBytes("A000000308")));
    std::vector<uint8_t> r;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, plugin(0xFD, 0x00, 0x00, {}, &r));
    TEST_ASSERT_TRUE(r.size() >= 3 && r[0] == 5);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, plugin(0xF8, 0x00, 0x00, {}, &r));
    TEST_ASSERT_EQUAL_INT(PIV_SERIAL_LEN, r.size());
}

static const char kAgePin[] = "13572468";

static void test_age_plugin_replay() {
    g_fake.pin = kAgePin;
    const std::vector<uint8_t> pinField = hexBytes("3133353732343638");

    // --generate --type tag --slot 1 (PIN once, touch always: the plugin defaults).
    pluginOpen();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_FILE_NOT_FOUND, pluginGetObject(0x5FC10D));  // occupancy
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_FILE_NOT_FOUND, pluginGetObject(0x5FA182));  // piv-data
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, plugin(0x20, 0x00, 0x80, pinField));
    std::vector<uint8_t> r;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, plugin(0xF7, 0x00, 0x9B, {}, &r));
    const uint8_t* v = nullptr; size_t vl = 0;
    TEST_ASSERT_TRUE(tlvFind(r.data(), r.size(), PIV_META_ALGORITHM, &v, &vl));
    TEST_ASSERT_EQUAL_HEX8(PIV_ALG_TDES, v[0]);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_FILE_NOT_FOUND, pluginGetObject(0x5FC109));  // no protected key
    // Default 3DES key (identity cipher in the fake): witness, then witness + challenge.
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, plugin(0x87, 0x03, 0x9B, hexBytes("7C028000"), &r));
    TEST_ASSERT_EQUAL_INT(12, r.size());
    std::vector<uint8_t> step2 = hexBytes("7C14 8008");
    step2.insert(step2.end(), r.begin() + 4, r.end());
    const std::vector<uint8_t> chal = hexBytes("8108 0102030405060708");
    step2.insert(step2.end(), chal.begin(), chal.end());
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, plugin(0x87, 0x03, 0x9B, step2, &r));
    TEST_ASSERT_EQUAL_HEX8(0x82, r[2]);
    // Random 3DES key, PIN-protected copy, admin flag.
    std::vector<uint8_t> setKey = hexBytes("03 9B 18");
    setKey.insert(setKey.end(), 24, 0x5A);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, plugin(0xFF, 0xFF, 0xFF, setKey));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_FILE_NOT_FOUND, pluginGetObject(0x5FC109));
    std::vector<uint8_t> prot = hexBytes("5C035FC109 531C 881A 8918");
    prot.insert(prot.end(), 24, 0x5A);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, plugin(0xDB, 0x3F, 0xFF, prot));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_FILE_NOT_FOUND, pluginGetObject(0x5FFF00));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, plugin(0xDB, 0x3F, 0xFF, hexBytes("5C035FFF00 5305 8003810102")));
    // GENERATE in 82 with AA 02 AB 02 inside AC.
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK,
                            plugin(0x47, 0x00, 0x82, hexBytes("AC09 800111 AA0102 AB0102"), &r));
    TEST_ASSERT_TRUE(tlvFind(r.data(), r.size(), PIV_TAG_PUBKEY, &v, &vl));
    // Self-signed certificate: one signature (PIN once verified, touch asked).
    g_fake.touchCalls = 0;
    std::vector<uint8_t> sign = hexBytes("7C24 8200 8120");
    sign.insert(sign.end(), 32, 0x33);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, plugin(0x87, 0x11, 0x82, sign, &r));
    TEST_ASSERT_EQUAL_INT(1, g_fake.touchCalls);
    // Certificate (here 400 bytes) in 70, 71 01 00, FE 00, chained.
    std::vector<uint8_t> cert(400, 0x30);
    std::vector<uint8_t> put = hexBytes("5C035FC10D 53820199 70820190");
    put.insert(put.end(), cert.begin(), cert.end());
    const std::vector<uint8_t> tail = hexBytes("710100 FE00");
    put.insert(put.end(), tail.begin(), tail.end());
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, plugin(0xDB, 0x3F, 0xFF, put));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, plugin(0xF7, 0x00, 0x82, {}, &r));
    g_fake.keyStatus = PIV_SW_CONDITIONS;  // no attestation key, as before the first need

    // --list: the objects of yubikey.rs SLOTS (80, 81 and 9B map to 5FC10B,
    // 5FC10C, 5FC10F); errors are skipped. Per hit:
    // GET METADATA (tag 01 = 11, tag 04 = public key) and the piv-data object.
    g_applet->deselect();
    pluginOpen();
    static const uint32_t kList[] = {
        0x5FC105, 0x5FC10A, 0x5FC10B, 0x5FFF01, 0x5FC10D, 0x5FC10E, 0x5FC10F, 0x5FC110,
        0x5FC111, 0x5FC112, 0x5FC113, 0x5FC114, 0x5FC115, 0x5FC116, 0x5FC117, 0x5FC118,
        0x5FC119, 0x5FC11A, 0x5FC11B, 0x5FC11C, 0x5FC11D, 0x5FC11E, 0x5FC11F, 0x5FC120,
        0x5FC101, 0x5FC10B, 0x5FC10C, 0x5FC10F};
    int found = 0;
    for (uint32_t obj : kList) {
        const uint16_t sw = pluginGetObject(obj, &r);
        if (sw == PIV_SW_OK && obj == 0x5FC10D) found++;
    }
    TEST_ASSERT_EQUAL_INT(1, found);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, plugin(0xF7, 0x00, 0x82, {}, &r));
    TEST_ASSERT_TRUE(tlvFind(r.data(), r.size(), PIV_META_ALGORITHM, &v, &vl));
    TEST_ASSERT_EQUAL_HEX8(PIV_ALG_ECC_P256, v[0]);
    TEST_ASSERT_TRUE(tlvFind(r.data(), r.size(), PIV_META_PUBLIC_KEY, &v, &vl));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_FILE_NOT_FOUND, pluginGetObject(0x5FA182));

    // Decrypt: open by serial, certificate, metadata, piv-data, empty VERIFY
    // (PIN once), VERIFY, ECDH with touch.
    g_applet->deselect();
    pluginOpen();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, pluginGetObject(0x5FC10D));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, plugin(0xF7, 0x00, 0x82, {}));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_FILE_NOT_FOUND, pluginGetObject(0x5FA182));
    TEST_ASSERT_EQUAL_HEX16(0x63C3, plugin(0x20, 0x00, 0x80, {}));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, plugin(0x20, 0x00, 0x80, pinField));
    std::vector<uint8_t> ecdh = hexBytes("7C45 8200 8541 04");
    ecdh.insert(ecdh.end(), 64, 0x11);
    g_fake.touchCalls = 0;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, plugin(0x87, 0x11, 0x82, ecdh, &r));
    TEST_ASSERT_EQUAL_INT(1, g_fake.touchCalls);
    const std::vector<uint8_t> head = hexBytes("7C22 8220");
    TEST_ASSERT_EQUAL_INT(head.size() + 32, r.size());
    TEST_ASSERT_EQUAL_HEX8_ARRAY(head.data(), r.data(), head.size());
    // Without the touch the card refuses; the plugin reports a failed decryption.
    g_fake.touchAnswer = false;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, plugin(0x87, 0x11, 0x82, ecdh));
}

// The badge menu may only make the touch policy bound to a key stricter
// (never < cached < always); each attempt reports one policy change, and the
// metadata ykman reads shows the new policy.
static void test_touch_policy_only_stricter() {
    TEST_ASSERT_TRUE(piv_touch_policy_stricter(PIV_TOUCH_POLICY_NEVER, PIV_TOUCH_POLICY_CACHED));
    TEST_ASSERT_TRUE(piv_touch_policy_stricter(PIV_TOUCH_POLICY_CACHED, PIV_TOUCH_POLICY_ALWAYS));
    TEST_ASSERT_TRUE(piv_touch_policy_stricter(PIV_TOUCH_POLICY_NEVER, PIV_TOUCH_POLICY_ALWAYS));
    TEST_ASSERT_FALSE(piv_touch_policy_stricter(PIV_TOUCH_POLICY_ALWAYS, PIV_TOUCH_POLICY_CACHED));
    TEST_ASSERT_FALSE(piv_touch_policy_stricter(PIV_TOUCH_POLICY_CACHED, PIV_TOUCH_POLICY_NEVER));
    TEST_ASSERT_FALSE(piv_touch_policy_stricter(PIV_TOUCH_POLICY_CACHED, PIV_TOUCH_POLICY_CACHED));
    TEST_ASSERT_FALSE(piv_touch_policy_stricter(PIV_TOUCH_POLICY_NEVER, PIV_TOUCH_POLICY_DEFAULT));
    TEST_ASSERT_FALSE(piv_touch_policy_stricter(PIV_TOUCH_POLICY_DEFAULT, PIV_TOUCH_POLICY_ALWAYS));

    // No key: no policy, nothing to raise.
    TEST_ASSERT_EQUAL_HEX8(PIV_TOUCH_POLICY_DEFAULT, piv_key_touch_policy(PIV_KEY_9A));
    TEST_ASSERT_FALSE(piv_raise_touch_policy(PIV_KEY_9A, PIV_TOUCH_POLICY_ALWAYS));
    TEST_ASSERT_FALSE(piv_raise_touch_policy(0x42, PIV_TOUCH_POLICY_ALWAYS));
    TEST_ASSERT_EQUAL_size_t(2, g_reports.size());
    assertReport(0, FEEDBACK_OP_POLICY, FEEDBACK_FAILED);
    g_reports.clear();

    doMgmtAuth();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generateKey(PIV_KEY_9A));  // touch default: never
    g_reports.clear();
    TEST_ASSERT_EQUAL_HEX8(PIV_TOUCH_POLICY_NEVER, piv_key_touch_policy(PIV_KEY_9A));
    TEST_ASSERT_TRUE(piv_raise_touch_policy(PIV_KEY_9A, PIV_TOUCH_POLICY_CACHED));
    TEST_ASSERT_FALSE(piv_raise_touch_policy(PIV_KEY_9A, PIV_TOUCH_POLICY_NEVER));
    TEST_ASSERT_FALSE(piv_raise_touch_policy(PIV_KEY_9A, PIV_TOUCH_POLICY_CACHED));
    TEST_ASSERT_EQUAL_HEX8(PIV_TOUCH_POLICY_CACHED, piv_key_touch_policy(PIV_KEY_9A));
    TEST_ASSERT_TRUE(piv_raise_touch_policy(PIV_KEY_9A, PIV_TOUCH_POLICY_ALWAYS));
    TEST_ASSERT_EQUAL_size_t(4, g_reports.size());
    assertReport(0, FEEDBACK_OP_POLICY, FEEDBACK_OK);
    assertReport(1, FEEDBACK_OP_POLICY, FEEDBACK_FAILED);
    assertReport(2, FEEDBACK_OP_POLICY, FEEDBACK_FAILED);
    assertReport(3, FEEDBACK_OP_POLICY, FEEDBACK_OK);

    int n = metadata(PIV_KEY_9A);
    const uint8_t* v = nullptr; size_t vl = 0;
    TEST_ASSERT_TRUE(tlvFind(g_resp, n - 2, PIV_META_POLICY, &v, &vl));
    TEST_ASSERT_EQUAL_HEX8(PIV_TOUCH_POLICY_ALWAYS, v[PIV_POLICY_TOUCH]);
    // The raised policy applies: the next signature asks.
    verifyPin();
    g_fake.touchCalls = 0;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, signWith(PIV_KEY_9A));
    TEST_ASSERT_EQUAL_INT(1, g_fake.touchCalls);
    TEST_ASSERT_FALSE(g_fake.touchCached);
}

// One report per operation: PIN checks with the retries left, management-key
// authentication on its final step, private-key use with its outcome. A PIN
// change the backend decides is reported by the backend; reads report nothing.
static void test_feedback_reports() {
    const uint8_t wrong[] = {'6', '5', '4', '3', '2', '1', 0xFF, 0xFF};
    TEST_ASSERT_EQUAL_HEX16(0x63C2, verifyField(wrong));
    assertReport(0, FEEDBACK_OP_VERIFY, FEEDBACK_WRONG, 2);
    uint8_t query[] = {0x00, 0x20, 0x00, 0x80};
    send(query, sizeof(query));
    TEST_ASSERT_EQUAL_size_t(1, g_reports.size());

    // A GENERATE refused before any key generation reports nothing: without
    // management authentication, and the OpenPGP read-public-key form (P1 81).
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, generateKey(PIV_KEY_9C));
    const uint8_t readPublic[] = {0x00, 0x47, 0x81, 0x00, 0x02, 0xB6, 0x00, 0x00};
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_INCORRECT_P1P2, swOf(send(readPublic, sizeof(readPublic))));
    TEST_ASSERT_EQUAL_size_t(1, g_reports.size());

    doMgmtAuth();
    assertReport(1, FEEDBACK_OP_VERIFY, FEEDBACK_OK);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generateKey(PIV_KEY_9C));
    assertReport(2, FEEDBACK_OP_KEY_CREATE, FEEDBACK_OK);

    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, signWith(PIV_KEY_9C));
    assertReport(3, FEEDBACK_OP_SIGN, FEEDBACK_FAILED);
    verifyPin();
    assertReport(4, FEEDBACK_OP_VERIFY, FEEDBACK_OK);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, signWith(PIV_KEY_9C));
    assertReport(5, FEEDBACK_OP_SIGN, FEEDBACK_OK);

    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, changeReference("123456", "24680"));
    TEST_ASSERT_EQUAL_size_t(6, g_reports.size());
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_CONDITIONS, changeReference("24680", "12"));
    assertReport(6, FEEDBACK_OP_CHANGE_PIN, FEEDBACK_FAILED);

    g_fake.blocked = true;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_AUTH_BLOCKED, verifyField(wrong));
    assertReport(7, FEEDBACK_OP_VERIFY, FEEDBACK_BLOCKED, 0);
    TEST_ASSERT_EQUAL_size_t(8, g_reports.size());
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_select_partial_and_foreign_aid);
    RUN_TEST(test_cla_other_than_iso_or_chain_refused);
    RUN_TEST(test_get_response_rest_dropped_by_next_command);
    RUN_TEST(test_select_abandons_open_chain);
    RUN_TEST(test_verify_success_and_logout);
    RUN_TEST(test_pin_change_elsewhere_ends_verified_pin);
    RUN_TEST(test_general_auth_sign_requires_pin);
    RUN_TEST(test_mgmt_auth_then_generate);
    RUN_TEST(test_get_data_chuid_and_discovery);
    RUN_TEST(test_refused_while_locked);
    RUN_TEST(test_get_version_and_serial);
    RUN_TEST(test_retired_slot_bounds);
    RUN_TEST(test_pin_policy_matrix);
    RUN_TEST(test_ecdh_on_retired_slot);
    RUN_TEST(test_object_store_round_trip_and_limits);
    RUN_TEST(test_object_access_rules);
    RUN_TEST(test_mgmt_key_algorithms);
    RUN_TEST(test_verify_format_is_strict);
    RUN_TEST(test_pin_always_allows_one_key_operation);
    RUN_TEST(test_metadata_from_key_table);
    RUN_TEST(test_change_reference_data);
    RUN_TEST(test_touch_policies);
    RUN_TEST(test_management_key_with_touch);
    RUN_TEST(test_ykman_info_surface);
    RUN_TEST(test_import_every_algorithm);
    RUN_TEST(test_import_refuses_malformed);
    RUN_TEST(test_generate_every_algorithm);
    RUN_TEST(test_private_operations);
    RUN_TEST(test_move_and_delete_key);
    RUN_TEST(test_reset_needs_confirmation);
    RUN_TEST(test_badge_pin_mode_has_no_puk);
    RUN_TEST(test_empty_pin_spares_the_badge_pin);
    RUN_TEST(test_own_pin_and_puk);
    RUN_TEST(test_set_pin_retries);
    RUN_TEST(test_attestation_certificate);
    RUN_TEST(test_attestation_authority_at_first_need);
    RUN_TEST(test_attestation_with_imported_authority);
    RUN_TEST(test_age_plugin_replay);
    RUN_TEST(test_feedback_reports);
    RUN_TEST(test_touch_policy_only_stricter);
    return UNITY_END();
}
