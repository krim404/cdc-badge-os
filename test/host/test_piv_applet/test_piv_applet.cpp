// Host unit tests for the PIV applet state machine (mod_piv).
//   - SELECT APT framing, partial AIDs, foreign AIDs and P1-P2
//   - CLA check, response chaining (rest dropped by any other command),
//     command chaining abandoned by an unrelated command
//   - VERIFY: retry query / wrong-PIN 63Cx / success / logout, strict format
//   - PIN-always: VERIFY immediately before the operation
//   - GET METADATA from the key table, PIN metadata
//   - GENERAL AUTHENTICATE sign gating + 7C{82 DER} framing
//   - management-key mutual authentication (identity cipher): 3DES and AES
//     block sizes, P1 must name the key's algorithm, SET MANAGEMENT KEY rules
//   - GENERATE gating on management auth
//   - GET DATA CHUID / Discovery object framing
//   - command-chaining reassembly for PUT DATA
//   - DER ECDSA signature encoding edge cases
//   - commands available while the applets are locked
//   - GET VERSION (major 5) and GET SERIAL (4 bytes from the state)
//   - object store: certificates of all slots, PIN-gated printed information,
//     admin data, one size limit for PUT and GET, generated objects read-only
//   - retired slots: bounds (6B00), PIN policy matrix AA/AB, ECDH and ECDSA
//     routing (crypto itself: piv_keys.cpp, not linked here)
//   - CHANGE REFERENCE DATA on the badge PIN, the blocked PUK, fixed answers
//     of RESET RETRY, ATTEST and SET PIN RETRIES, the empty PIN
//   - touch policies (always, cached) and the management key with touch
//   - CHUID / CCC storage, ykman info surface, IMPORT KEY, RESET
//   - age-plugin-yubikey 0.6.0 APDU replay: --generate --type tag, --list, decrypt
// Run with: pio test -e native
//
// The applet reaches hardware only through piv_backend_t, injected here as an
// in-memory fake, so the whole command surface runs on the host.

#include <unity.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "cdc_log.h"
#include "../../../main/tropic_slot_map.h"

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

// --- fake backend ----------------------------------------------------------
constexpr uint8_t kRetired = PIV_RETIRED_KEY_COUNT;

struct Fake {
    bool keyPresent[PIV_KEY_SLOTS_MAX] = {};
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

static bool isSoftKey(uint8_t ref) { return ref == PIV_KEY_9D || pivKeyIndex(ref, kRetired) >= PIV_STANDARD_KEYS; }

static bool fkPresent(uint8_t ref) {
    int i = pivKeyIndex(ref, kRetired);
    return i >= 0 && g_fake.keyPresent[i];
}
static bool fkSign(uint8_t ref, const uint8_t[32], uint8_t rs[64]) {
    if (!fkPresent(ref)) return false;
    // Deterministic signature: r has a leading zero + high bit, s is plain.
    memset(rs, 0, 64);
    rs[0] = 0x00; rs[1] = 0x80; rs[31] = 0x11;   // r
    rs[32] = 0x22; rs[63] = 0x33;                // s
    return true;
}
static bool fkGenerate(uint8_t ref, uint8_t pinPolicy, uint8_t touchPolicy, uint8_t pub[65]) {
    int i = pivKeyIndex(ref, kRetired); if (i < 0) return false;
    g_fake.keyPresent[i] = true;
    g_fake.state.key_policy[i][PIV_POLICY_PIN] = pinPolicy;
    g_fake.state.key_policy[i][PIV_POLICY_TOUCH] = touchPolicy;
    g_fake.state.key_origin[i] = PIV_ORIGIN_GENERATED;
    pub[0] = 0x04; memset(pub + 1, 0xAB, 64);
    return true;
}
static bool fkImport(uint8_t ref, const uint8_t scalar[PIV_EC_SCALAR_LEN], uint8_t pinPolicy,
                     uint8_t touchPolicy) {
    static const uint8_t kZero[PIV_EC_SCALAR_LEN] = {};
    int i = pivKeyIndex(ref, kRetired);
    if (i < 0 || memcmp(scalar, kZero, PIV_EC_SCALAR_LEN) == 0) return false;
    g_fake.keyPresent[i] = true;
    g_fake.state.key_policy[i][PIV_POLICY_PIN] = pinPolicy;
    g_fake.state.key_policy[i][PIV_POLICY_TOUCH] = touchPolicy;
    g_fake.state.key_origin[i] = PIV_ORIGIN_IMPORTED;
    return true;
}
static bool fkPubkey(uint8_t ref, uint8_t pub[65]) {
    if (!fkPresent(ref)) return false;
    pub[0] = 0x04; memset(pub + 1, 0xCD, 64); return true;
}
static bool fkEcdh(uint8_t ref, const uint8_t[65], uint8_t sharedX[32]) {
    if (!fkPresent(ref) || !isSoftKey(ref)) return false;
    memset(sharedX, 0x5A, 32);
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
static uint8_t fkPinRetries() { return g_fake.retries; }
static uint8_t fkPinRetriesMax() { return 3; }
static bool fkPinBlocked() { return g_fake.blocked; }
static uint32_t g_pinEpoch = 0;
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
    int i = pivKeyIndex(ref, kRetired); if (i < 0) return false;
    g_fake.state.key_policy[i][PIV_POLICY_TOUCH] = touchPolicy;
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
static bool fkObjectStore(uint32_t obj, const uint8_t* data, size_t len) {
    if (len == 0) g_objects.erase(obj);
    else g_objects[obj].assign(data, data + len);
    return true;
}
static bool fkReset() {
    g_fake.resets++;
    memset(g_fake.keyPresent, 0, sizeof(g_fake.keyPresent));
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
    fkPresent, fkSign, fkGenerate, fkImport, fkPubkey, fkEcdh,
    fkPinVerify, fkPinChange, fkPinRetries, fkPinRetriesMax, fkPinBlocked, fkPinEpoch,
    fkMgmtEncrypt, fkMgmtSetKey, fkTouchConfirm,
    fkKeySetTouch,
    fkStateLoad, fkObjectLoad, fkObjectStore, fkReset, fkRng,
    kRetired,
};

static const scard_applet_t* g_applet = nullptr;
static uint8_t g_resp[512];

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
    g_fake.keyPresent[0] = true;  // 9A present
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

static void test_der_encoding_edge_cases() {
    // r with high bit set requires a 0x00 pad; s with a leading zero drops it.
    uint8_t rs[64];
    memset(rs, 0, 64);
    rs[0] = 0x80; rs[31] = 0x01;   // r: 0x80..01 -> pad
    rs[32] = 0x00; rs[33] = 0x7F;  // s: leading zero stripped, 0x7F no pad
    uint8_t out[80];
    size_t n = derEncodeEcdsaSig(rs, out, sizeof(out));
    TEST_ASSERT_TRUE(n > 0);
    TEST_ASSERT_EQUAL_HEX8(0x30, out[0]);      // SEQUENCE
    TEST_ASSERT_EQUAL_HEX8(0x02, out[2]);      // INTEGER r
    TEST_ASSERT_EQUAL_HEX8(0x21, out[3]);      // r length 33 (padded)
    TEST_ASSERT_EQUAL_HEX8(0x00, out[4]);      // pad byte
    TEST_ASSERT_EQUAL_HEX8(0x80, out[5]);      // r MSB
}

static bool refusedLocked(uint8_t ins, uint8_t p2 = 0) {
    apdu_t a = {};
    a.ins = ins;
    a.p2 = p2;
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
    TEST_ASSERT_TRUE(refusedLocked(PIV_INS_RESET));

    // The factory management key is public.
    TEST_ASSERT_TRUE(refusedLocked(PIV_INS_GENERAL_AUTH, PIV_KEY_9B));
    g_fake.state.mgmt_is_default = 0;
    TEST_ASSERT_FALSE(refusedLocked(PIV_INS_GENERAL_AUTH, PIV_KEY_9B));

    // Keys: refused only when neither the PIN nor the touch policy asks.
    TEST_ASSERT_FALSE(refusedLocked(PIV_INS_GENERAL_AUTH, PIV_KEY_9A));
    TEST_ASSERT_TRUE(refusedLocked(PIV_INS_GENERAL_AUTH, PIV_KEY_9E));  // slot default
    const int idx = pivKeyIndex(PIV_KEY_RETIRED_FIRST, kRetired);
    uint8_t* policy = g_fake.state.key_policy[idx];
    policy[PIV_POLICY_PIN] = PIV_PIN_POLICY_NEVER;
    policy[PIV_POLICY_TOUCH] = PIV_TOUCH_POLICY_NEVER;
    TEST_ASSERT_TRUE(refusedLocked(PIV_INS_GENERAL_AUTH, PIV_KEY_RETIRED_FIRST));
    policy[PIV_POLICY_TOUCH] = PIV_TOUCH_POLICY_CACHED;
    TEST_ASSERT_FALSE(refusedLocked(PIV_INS_GENERAL_AUTH, PIV_KEY_RETIRED_FIRST));
    policy[PIV_POLICY_TOUCH] = PIV_TOUCH_POLICY_NEVER;
    policy[PIV_POLICY_PIN] = PIV_PIN_POLICY_ONCE;
    TEST_ASSERT_FALSE(refusedLocked(PIV_INS_GENERAL_AUTH, PIV_KEY_RETIRED_FIRST));
}

static void test_get_version_and_serial() {
    // Short APDUs without Le, as yubikey.rs sends them, and with Le = 00.
    uint8_t version[] = {0x00, 0xFD, 0x00, 0x00, 0x00};
    int n = send(version, sizeof(version));
    TEST_ASSERT_EQUAL_INT(5, n);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, swOf(n));
    TEST_ASSERT_EQUAL_UINT8(5, g_resp[0]);
    TEST_ASSERT_TRUE(g_resp[1] >= 3 && g_resp[1] < 7);  // 5.3 to 5.6: metadata, 3DES default

    uint8_t serial[] = {0x00, 0xF8, 0x00, 0x00};
    n = send(serial, sizeof(serial));
    TEST_ASSERT_EQUAL_INT(PIV_SERIAL_LEN + 2, n);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(g_fake.state.serial, g_resp, PIV_SERIAL_LEN);
    n = send(serial, sizeof(serial));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(g_fake.state.serial, g_resp, PIV_SERIAL_LEN);
}

// GENERATE P-256 on keyRef with optional AA / AB policy bytes (0 = absent).
static uint16_t generateKey(uint8_t keyRef, uint8_t pinPolicy = 0, uint8_t touchPolicy = 0) {
    uint8_t inner[16]; size_t ip = 0;
    uint8_t alg = PIV_ALG_ECC_P256;
    tlvWrite(inner, sizeof(inner), &ip, 0x80, &alg, 1);
    if (pinPolicy) tlvWrite(inner, sizeof(inner), &ip, PIV_TAG_PIN_POLICY, &pinPolicy, 1);
    if (touchPolicy) tlvWrite(inner, sizeof(inner), &ip, PIV_TAG_TOUCH_POLICY, &touchPolicy, 1);
    uint8_t data[24]; size_t dp = 0;
    tlvWrite(data, sizeof(data), &dp, PIV_TAG_ALG_ID, inner, ip);
    uint8_t apdu[40] = {0x00, 0x47, 0x00, keyRef, static_cast<uint8_t>(dp)};
    memcpy(apdu + 5, data, dp);
    return swOf(send(apdu, 5 + dp));
}

// GENERAL AUTHENTICATE on keyRef: 7C { 82 00, <tag> <value> }.
static int authenticate(uint8_t keyRef, uint8_t tag, const uint8_t* value, uint8_t valueLen) {
    uint8_t inner[80]; size_t ip = 0;
    tlvWrite(inner, sizeof(inner), &ip, PIV_TAG_RESPONSE, nullptr, 0);
    tlvWrite(inner, sizeof(inner), &ip, tag, value, valueLen);
    uint8_t data[96]; size_t dp = 0;
    tlvWrite(data, sizeof(data), &dp, PIV_TAG_DYN_AUTH, inner, ip);
    uint8_t apdu[112] = {0x00, 0x87, PIV_ALG_ECC_P256, keyRef, static_cast<uint8_t>(dp)};
    memcpy(apdu + 5, data, dp);
    apdu[5 + dp] = 0x00;
    return send(apdu, 6 + dp);
}

static uint16_t signWith(uint8_t keyRef) {
    uint8_t digest[32]; memset(digest, 0x5A, sizeof(digest));
    return swOf(authenticate(keyRef, PIV_TAG_CHALLENGE, digest, sizeof(digest)));
}

static void test_retired_slot_bounds() {
    doMgmtAuth();
    const uint8_t last = PIV_KEY_RETIRED_FIRST + kRetired - 1;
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
    const int idx = pivKeyIndex(k, kRetired);
    TEST_ASSERT_EQUAL_HEX8(PIV_PIN_POLICY_ONCE, g_fake.state.key_policy[idx][PIV_POLICY_PIN]);
    TEST_ASSERT_EQUAL_HEX8(PIV_TOUCH_POLICY_NEVER, g_fake.state.key_policy[idx][PIV_POLICY_TOUCH]);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generateKey(PIV_KEY_9C));
    TEST_ASSERT_EQUAL_HEX8(PIV_PIN_POLICY_ALWAYS,
                           g_fake.state.key_policy[pivKeyIndex(PIV_KEY_9C, kRetired)][PIV_POLICY_PIN]);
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

static void test_object_store_round_trip_and_limits() {
    doMgmtAuth();
    std::vector<uint8_t> cert(PIV_OBJECT_MAX);
    for (size_t i = 0; i < cert.size(); i++) cert[i] = static_cast<uint8_t>(i * 7);
    const uint32_t retiredLast = PIV_OBJ_CERT_RETIRED_FIRST + kRetired - 1;

    // Largest object: PUT and GET agree byte for byte, for every slot's certificate.
    const uint32_t certs[] = {PIV_OBJ_CERT_9A, PIV_OBJ_CERT_9C, PIV_OBJ_CERT_9D, PIV_OBJ_CERT_9E,
                              PIV_OBJ_CERT_RETIRED_FIRST, retiredLast};
    for (uint32_t obj : certs) {
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, putObject(obj, cert.data(), cert.size()));
        std::vector<uint8_t> back;
        TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, getObject(obj, &back));
        TEST_ASSERT_TRUE(back == cert);
    }
    // One byte more is refused and nothing is stored.
    std::vector<uint8_t> big(PIV_OBJECT_MAX + 1, 0x11);
    g_objects.clear();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_NO_SPACE, putObject(PIV_OBJ_CERT_9A, big.data(), big.size()));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_FILE_NOT_FOUND, getObject(PIV_OBJ_CERT_9A, nullptr));
    // Certificate of a retired slot this card does not have.
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, putObject(retiredLast + 1, cert.data(), 10));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_FILE_NOT_FOUND, getObject(retiredLast + 1, nullptr));
    // Empty value deletes.
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, putObject(PIV_OBJ_CERT_9C, cert.data(), 10));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, putObject(PIV_OBJ_CERT_9C, nullptr, 0));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_FILE_NOT_FOUND, getObject(PIV_OBJ_CERT_9C, nullptr));
}

static void test_object_access_rules() {
    doMgmtAuth();
    const uint8_t printed[] = {0x88, 0x03, 0x89, 0x01, 0x42};
    const uint8_t admin[] = {0x80, 0x03, 0x81, 0x01, 0x02};
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, putObject(PIV_OBJ_PRINTED, printed, sizeof(printed)));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, putObject(PIV_OBJ_ADMIN, admin, sizeof(admin)));
    // Printed information only after VERIFY, admin data always.
    std::vector<uint8_t> back;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, getObject(PIV_OBJ_PRINTED, &back));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, getObject(PIV_OBJ_ADMIN, &back));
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
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, putObject(0x5FC103, admin, sizeof(admin)));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_FILE_NOT_FOUND, getObject(0x5FC103, nullptr));
    // Without management authentication nothing is written.
    g_applet->deselect();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, putObject(PIV_OBJ_ADMIN, nullptr, 0));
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
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, setMgmtKey(PIV_ALG_AES192, 24));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, setMgmtKey(PIV_ALG_AES256, 24));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, setMgmtKey(PIV_ALG_TDES, 16));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, setMgmtKey(PIV_ALG_AES256, 32));
    TEST_ASSERT_EQUAL_HEX8(PIV_ALG_AES256, g_fake.state.mgmt_alg);

    // A new session authenticates with the new algorithm and its 16-byte block.
    g_applet->deselect();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, mgmtAuthAs(PIV_ALG_TDES));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, mgmtAuthAs(PIV_ALG_AES256));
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

static void test_pin_always_needs_verify_right_before() {
    doMgmtAuth();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generateKey(PIV_KEY_9C));  // default: always
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generateKey(PIV_KEY_9A));  // default: once
    verifyPin();
    // Any command between VERIFY and the signature uses the PIN up.
    uint8_t chuid[] = {0x00, 0xCB, 0x3F, 0xFF, 0x05, 0x5C, 0x03, 0x5F, 0xC1, 0x02, 0x00};
    send(chuid, sizeof(chuid));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, signWith(PIV_KEY_9C));
    verifyPin();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, signWith(PIV_KEY_9C));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, signWith(PIV_KEY_9C));
    // The session PIN for once-keys stays.
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, signWith(PIV_KEY_9A));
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
    uint8_t apdu[] = {0x00, 0xF7, 0x00, ref, 0x00};
    return send(apdu, sizeof(apdu));
}

static void test_metadata_from_key_table() {
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_REF_NOT_FOUND, swOf(metadata(PIV_KEY_9A)));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_REF_NOT_FOUND, swOf(metadata(PIV_KEY_RETIRED_FIRST + kRetired)));

    doMgmtAuth();
    const uint8_t k = PIV_KEY_RETIRED_FIRST + kRetired - 1;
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
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, putObject(PIV_OBJ_CERT_9A, gz, sizeof(gz)));
    std::vector<uint8_t> back;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, getObject(PIV_OBJ_CERT_9A, &back));
    TEST_ASSERT_EQUAL_INT(sizeof(gz), back.size());
    TEST_ASSERT_EQUAL_HEX8_ARRAY(gz, back.data(), sizeof(gz));
}

// IMPORT KEY: 06 <scalar> [AA] [AB] into slot P2, P-256 only.
static uint16_t importKey(uint8_t keyRef, uint8_t scalarByte, uint8_t alg = PIV_ALG_ECC_P256,
                          uint8_t scalarLen = PIV_EC_SCALAR_LEN, uint8_t pinPolicy = 0,
                          uint8_t touchPolicy = 0) {
    uint8_t scalar[PIV_EC_SCALAR_LEN + 1];
    memset(scalar, scalarByte, sizeof(scalar));
    uint8_t data[48]; size_t dp = 0;
    tlvWrite(data, sizeof(data), &dp, PIV_TAG_EC_PRIVATE, scalar, scalarLen);
    if (pinPolicy) tlvWrite(data, sizeof(data), &dp, PIV_TAG_PIN_POLICY, &pinPolicy, 1);
    if (touchPolicy) tlvWrite(data, sizeof(data), &dp, PIV_TAG_TOUCH_POLICY, &touchPolicy, 1);
    uint8_t apdu[64] = {0x00, 0xFE, alg, keyRef, static_cast<uint8_t>(dp)};
    memcpy(apdu + 5, data, dp);
    return swOf(send(apdu, 5 + dp));
}

static void test_import_key() {
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, importKey(PIV_KEY_9A, 0x11));
    doMgmtAuth();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_WRONG_P1P2, importKey(PIV_KEY_RETIRED_FIRST + kRetired, 0x11));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, importKey(PIV_KEY_9A, 0x11, 0x07));  // RSA 2048
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, importKey(PIV_KEY_9A, 0x11, PIV_ALG_ECC_P256, 31));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID, importKey(PIV_KEY_9A, 0x00));  // backend refuses
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_DATA_INVALID,
                            importKey(PIV_KEY_9A, 0x11, PIV_ALG_ECC_P256, PIV_EC_SCALAR_LEN, 0x04));
    const uint8_t k = PIV_KEY_RETIRED_FIRST;
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, importKey(k, 0x11, PIV_ALG_ECC_P256, PIV_EC_SCALAR_LEN,
                                                 PIV_PIN_POLICY_NEVER, PIV_TOUCH_POLICY_CACHED));
    int n = metadata(k);
    const uint8_t* v = nullptr; size_t vl = 0;
    TEST_ASSERT_TRUE(tlvFind(g_resp, n - 2, PIV_META_ORIGIN, &v, &vl));
    TEST_ASSERT_EQUAL_HEX8(PIV_ORIGIN_IMPORTED, v[0]);
    TEST_ASSERT_TRUE(tlvFind(g_resp, n - 2, PIV_META_POLICY, &v, &vl));
    const uint8_t policy[] = {PIV_PIN_POLICY_NEVER, PIV_TOUCH_POLICY_CACHED};
    TEST_ASSERT_EQUAL_HEX8_ARRAY(policy, v, sizeof(policy));
    // Without AA the slot default applies (9C: always).
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, importKey(PIV_KEY_9C, 0x22));
    TEST_ASSERT_EQUAL_HEX8(PIV_PIN_POLICY_ALWAYS,
                           g_fake.state.key_policy[pivKeyIndex(PIV_KEY_9C, kRetired)][PIV_POLICY_PIN]);
}

static uint16_t resetCard() {
    const uint8_t apdu[] = {0x00, 0xFB, 0x00, 0x00};
    return swOf(send(apdu, sizeof(apdu)));
}

static void test_reset_needs_confirmation() {
    doMgmtAuth();
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, generateKey(PIV_KEY_9A));
    const uint8_t cert[] = {0x70, 0x01, 0x00};
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_OK, putObject(PIV_OBJ_CERT_9A, cert, sizeof(cert)));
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
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_FILE_NOT_FOUND, getObject(PIV_OBJ_CERT_9A, nullptr));
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_SECURITY_STATUS, generateKey(PIV_KEY_9A));
    uint8_t query[] = {0x00, 0x20, 0x00, 0x80};
    TEST_ASSERT_EQUAL_HEX16(0x63C3, swOf(send(query, sizeof(query))));
}

// No PUK (blocked), no attestation key, fixed PIN retry counters.
static void test_puk_attest_and_retries_answers() {
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_AUTH_BLOCKED, changeReference("12345678", "87654321", PIV_KEY_PUK));
    uint8_t unblock[5 + 16] = {0x00, 0x2C, 0x00, 0x80, 0x10};
    memset(unblock + 5, '1', 16);
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_AUTH_BLOCKED, swOf(send(unblock, sizeof(unblock))));
    const uint8_t attest[] = {0x00, 0xF9, PIV_KEY_9A, 0x00, 0x00};
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_REF_NOT_FOUND, swOf(send(attest, sizeof(attest))));
    const uint8_t retries[] = {0x00, 0xFA, 0x05, 0x05};
    TEST_ASSERT_EQUAL_HEX16(PIV_SW_CONDITIONS, swOf(send(retries, sizeof(retries))));
    TEST_ASSERT_EQUAL_UINT8(3, g_fake.retries);
}

// The empty PIN (padding only) is a wrong PIN; ykman piv reset relies on it.
static void test_empty_pin_is_a_wrong_pin() {
    const uint8_t empty[8] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    TEST_ASSERT_EQUAL_HEX16(0x63C2, verifyField(empty));
    TEST_ASSERT_EQUAL_HEX16(0x63C1, verifyField(empty));
    TEST_ASSERT_EQUAL_UINT8(1, g_fake.retries);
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

static void assertReport(size_t i, feedback_op_t op, feedback_result_t result,
                         int remaining = FEEDBACK_REMAINING_UNKNOWN) {
    TEST_ASSERT_TRUE(i < g_reports.size());
    TEST_ASSERT_EQUAL(FEEDBACK_SVC_PIV, g_reports[i].service);
    TEST_ASSERT_EQUAL(op, g_reports[i].op);
    TEST_ASSERT_EQUAL(result, g_reports[i].result);
    TEST_ASSERT_EQUAL_INT(remaining, g_reports[i].remaining);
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
    RUN_TEST(test_der_encoding_edge_cases);
    RUN_TEST(test_refused_while_locked);
    RUN_TEST(test_get_version_and_serial);
    RUN_TEST(test_retired_slot_bounds);
    RUN_TEST(test_pin_policy_matrix);
    RUN_TEST(test_ecdh_on_retired_slot);
    RUN_TEST(test_object_store_round_trip_and_limits);
    RUN_TEST(test_object_access_rules);
    RUN_TEST(test_mgmt_key_algorithms);
    RUN_TEST(test_verify_format_is_strict);
    RUN_TEST(test_pin_always_needs_verify_right_before);
    RUN_TEST(test_metadata_from_key_table);
    RUN_TEST(test_change_reference_data);
    RUN_TEST(test_touch_policies);
    RUN_TEST(test_management_key_with_touch);
    RUN_TEST(test_ykman_info_surface);
    RUN_TEST(test_import_key);
    RUN_TEST(test_reset_needs_confirmation);
    RUN_TEST(test_puk_attest_and_retries_answers);
    RUN_TEST(test_empty_pin_is_a_wrong_pin);
    RUN_TEST(test_age_plugin_replay);
    RUN_TEST(test_feedback_reports);
    RUN_TEST(test_touch_policy_only_stricter);
    return UNITY_END();
}
