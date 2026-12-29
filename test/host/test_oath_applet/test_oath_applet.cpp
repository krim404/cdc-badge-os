// Host unit tests for the YKOATH applet (mod_2fa OathApplet).
//   - SELECT version/devid framing, lock state
//   - PUT wire format (name mapping, property byte without length, IMF,
//     field order, malformed fields), label limit, replace by issuer + label
//   - LIST / CALCULATE (full and truncated) / CALCULATE ALL framing, HOTP
//     without challenge, a full credential list through SEND REMAINING
//   - RENAME, DELETE of a missing credential
//   - access-key SET CODE / VALIDATE, two attempts per SELECT challenge,
//     status words, SEND REMAINING behind the session
//   - RESET, also with a failed erase; an unreadable access key
//   - 6A80 for refused PUT data, 6A84 only for a full store, never 6581
//   - confirmations on the badge: CALCULATE and RENAME of a touch credential, RESET, the
//     first access key
//   - commands available while the applets are locked, the limit of failed
//     VALIDATE attempts
// Run with: pio test -e native
//
// The applet reaches the credential store only through oath_backend_t, an
// in-memory fake here with a fixed pseudo-HMAC; the RFC 6238/4226 vectors of
// OathStore are not part of this test.

#include <unity.h>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "cdc_log.h"

#include "../../../components/cdc_scard/src/apdu.cpp"
#include "../../../components/cdc_scard/src/resp_chain.cpp"
#include "../../../components/mod_2fa/src/OathApplet.cpp"
#include "../fakes/CryptoFake.h"

extern "C" void log_write(log_level_t, const char*, const char*, ...) {}

static uint32_t g_lockCount = 0;
extern "C" uint32_t usb_applets_lock_count(void) { return g_lockCount; }

// Feedback reports to the badge user, recorded in order; session marks a
// report through feedback_report_session().
struct Report {
    feedback_op_t op;
    feedback_result_t result;
    bool session;
};
static std::vector<Report> g_reports;
extern "C" void feedback_report(feedback_service_t service, feedback_op_t op, feedback_result_t result) {
    TEST_ASSERT_EQUAL(FEEDBACK_SVC_OATH, service);
    g_reports.push_back({op, result, false});
}
extern "C" void feedback_report_session(feedback_service_t service, feedback_op_t op,
                                        feedback_result_t result) {
    TEST_ASSERT_EQUAL(FEEDBACK_SVC_OATH, service);
    g_reports.push_back({op, result, true});
}
extern "C" void feedback_report_verify(feedback_service_t service, bool accepted, int remaining) {
    TEST_ASSERT_EQUAL(FEEDBACK_SVC_OATH, service);
    TEST_ASSERT_EQUAL_INT(FEEDBACK_REMAINING_UNKNOWN, remaining);
    g_reports.push_back({FEEDBACK_OP_VERIFY, accepted ? FEEDBACK_OK : FEEDBACK_WRONG, false});
}

// --- fake backend ----------------------------------------------------------
struct FakeEntry {
    bool used;
    char name[OATH_META_NAME_MAX + 1];
    char issuer[OATH_META_ISSUER_MAX + 1];
    uint8_t type;      // 0 TOTP, 1 HOTP, 2 CR
    uint8_t algorithm;
    uint8_t digits;
    uint32_t period;
    uint8_t flags;
    uint8_t secret[64];
    uint8_t secretLen;
};

static constexpr uint16_t CAP = OATH_MAX_CREDENTIALS;
static FakeEntry g_entries[CAP];
static bool g_hasAkey = false;
static uint8_t g_akey[16];

static uint16_t fkCapacity() { return CAP; }
static bool fkRead(uint16_t slot, oath_meta_t* out) {
    if (slot >= CAP || !g_entries[slot].used) { out->used = false; return false; }
    const FakeEntry& e = g_entries[slot];
    out->used = true;
    strncpy(out->name, e.name, sizeof(out->name));
    strncpy(out->issuer, e.issuer, sizeof(out->issuer));
    out->type = e.type; out->algorithm = e.algorithm; out->digits = e.digits;
    out->period = e.period; out->flags = e.flags;
    return true;
}
// Fake HMAC: byte i is 0x10 + i; the last byte (0x10 + len - 1) selects the
// truncation offset (low nibble).
static bool g_calculateOk = true;
static int g_brokenSlot = -1;  // the slot whose record cannot be read
static bool fkCalculate(uint16_t slot, const uint8_t[8], uint8_t hmac[OATH_MAX_HMAC_LEN],
                        size_t* hmacLen, uint8_t* digits) {
    if (!g_calculateOk || slot == g_brokenSlot) return false;
    if (slot >= CAP || !g_entries[slot].used) return false;
    *hmacLen = 20;
    for (size_t i = 0; i < *hmacLen; i++) hmac[i] = static_cast<uint8_t>(0x10 + i);
    *digits = g_entries[slot].digits;
    return true;
}
static uint64_t g_lastCounter = 0;
// The period limits of OathStore.
static bool fkValid(uint8_t type, const char*, const char*, uint8_t digits, uint32_t period, uint8_t) {
    return digits >= 6 && digits <= 8 && (type != 0 || (period >= 15 && period <= 300));
}
static bool g_putOk = true;
static oath_put_t fkPut(uint8_t type, const char* name, const char* issuer,
                  const uint8_t* key, uint8_t keyLen, uint8_t digits,
                  uint32_t period, uint8_t algorithm, uint64_t counter, uint8_t flags) {
    if (!g_putOk) return OATH_PUT_FAILED;
    int target = -1;
    for (uint16_t s = 0; s < CAP && target < 0; s++) {
        const FakeEntry& e = g_entries[s];
        if (e.used && e.type != 2 && strcmp(e.name, name) == 0 && strcmp(e.issuer, issuer) == 0) target = s;
    }
    for (uint16_t s = 0; s < CAP && target < 0; s++) {
        if (!g_entries[s].used) target = s;
    }
    if (target < 0) return OATH_PUT_NO_SPACE;
    FakeEntry& e = g_entries[target];
    memset(&e, 0, sizeof(e));
    e.used = true;
    strncpy(e.name, name, sizeof(e.name) - 1);
    strncpy(e.issuer, issuer, sizeof(e.issuer) - 1);
    e.type = type; e.algorithm = algorithm; e.digits = digits;
    e.period = period; e.flags = flags;
    e.secretLen = keyLen; memcpy(e.secret, key, keyLen);
    g_lastCounter = counter;
    return OATH_PUT_OK;
}
static bool fkRename(uint16_t slot, const char* name, const char* issuer, uint32_t period) {
    if (slot >= CAP || !g_entries[slot].used) return false;
    FakeEntry& e = g_entries[slot];
    memset(e.name, 0, sizeof(e.name)); memset(e.issuer, 0, sizeof(e.issuer));
    strncpy(e.name, name, sizeof(e.name) - 1);
    strncpy(e.issuer, issuer, sizeof(e.issuer) - 1);
    e.period = period;
    return true;
}
static bool fkRemove(uint16_t slot) {
    if (slot >= CAP || !g_entries[slot].used) return false;
    g_entries[slot].used = false; return true;
}
static bool g_wipeOk = true;
static bool fkWipeAll() { if (!g_wipeOk) return false; for (auto& e : g_entries) e.used = false; return true; }
static void fkDevId(uint8_t out[8]) { for (int i = 0; i < 8; i++) out[i] = static_cast<uint8_t>(0x10 + i); }
static bool g_akeyReadable = true;
static oath_akey_t fkAkeyGet(uint8_t out[16]) {
    if (!g_akeyReadable) return OATH_AKEY_UNREADABLE;
    if (!g_hasAkey) return OATH_AKEY_NONE;
    memcpy(out, g_akey, 16);
    return OATH_AKEY_SET;
}
static bool fkAkeySet(const uint8_t key[16]) { memcpy(g_akey, key, 16); g_hasAkey = true; return true; }
static void fkAkeyClear() { g_hasAkey = false; }
// Deterministic non-crypto pseudo-HMAC: self-consistent for the auth flow test.
static bool fkHmac(const uint8_t* key, size_t keyLen, const uint8_t* data, size_t dataLen,
                   uint8_t out[20]) {
    for (int i = 0; i < 20; i++)
        out[i] = static_cast<uint8_t>(key[i % keyLen] ^ data[i % dataLen] ^ (i * 7));
    return true;
}
static uint8_t g_seed = 0x30;
static bool fkRng(uint8_t* buf, size_t len) {
    for (size_t i = 0; i < len; i++) buf[i] = static_cast<uint8_t>(g_seed + i);
    g_seed = static_cast<uint8_t>(g_seed + 0x11);
    return true;
}

// Confirmations on the badge: calls, the answer the fake user gives, last names.
static int g_confirmCalls = 0;
static bool g_confirmAnswer = true;
static oath_confirm_t g_confirmReason;
static std::string g_confirmName, g_confirmNewName;
static void (*g_duringConfirm)() = nullptr;  // runs while the prompt is open
static bool fkConfirm(oath_confirm_t reason, const char* name, const char* newName) {
    g_confirmCalls++;
    g_confirmReason = reason;
    g_confirmName = name ? name : "";
    g_confirmNewName = newName ? newName : "";
    if (g_duringConfirm) g_duringConfirm();
    return g_confirmAnswer;
}

static const oath_backend_t kBackend = {
    fkCapacity, fkRead, fkCalculate, fkValid, fkPut, fkRename, fkRemove, fkWipeAll,
    fkDevId, fkAkeyGet, fkAkeySet, fkAkeyClear, fkHmac, fkRng, fkConfirm,
};

static const scard_applet_t* g_applet = nullptr;
static uint8_t g_rsp[512];

void setUp() {
    memset(g_entries, 0, sizeof(g_entries));
    g_hasAkey = false;
    g_akeyReadable = true;
    g_wipeOk = true;
    g_calculateOk = true;
    g_brokenSlot = -1;
    g_putOk = true;
    g_duringConfirm = nullptr;
    g_confirmCalls = 0;
    g_confirmAnswer = true;
    g_lockCount++;
    g_reports.clear();
    oath_set_backend(&kBackend);
    g_applet = oath_applet();
    g_applet->deselect();
}
void tearDown() {}

static int send(const uint8_t* a, size_t n) {
    return g_applet->process_apdu(a, n, g_rsp, sizeof(g_rsp));
}
static uint16_t swOf(int n) { return static_cast<uint16_t>((g_rsp[n - 2] << 8) | g_rsp[n - 1]); }

static int selectApplet() {
    const uint8_t aid[] = {0xA0, 0x00, 0x00, 0x05, 0x27, 0x21, 0x01};
    uint8_t apdu[16] = {0x00, 0xA4, 0x04, 0x00, sizeof(aid)};
    memcpy(apdu + 5, aid, sizeof(aid));
    apdu[5 + sizeof(aid)] = 0x00;
    return send(apdu, 6 + sizeof(aid));
}

// TLV-71 name PUT helper.
static int putCred(const char* name, uint8_t typeAlgo, uint8_t digits,
                   const uint8_t* secret, uint8_t secretLen) {
    uint8_t data[128]; size_t p = 0;
    size_t nl = strlen(name);
    data[p++] = 0x71; data[p++] = static_cast<uint8_t>(nl);
    memcpy(data + p, name, nl); p += nl;
    data[p++] = 0x73; data[p++] = static_cast<uint8_t>(2 + secretLen);
    data[p++] = typeAlgo; data[p++] = digits;
    memcpy(data + p, secret, secretLen); p += secretLen;
    uint8_t apdu[160] = {0x00, 0x01, 0x00, 0x00, static_cast<uint8_t>(p)};
    memcpy(apdu + 5, data, p);
    return send(apdu, 5 + p);
}

// --- tests -----------------------------------------------------------------
static void test_select_unlocked() {
    int n = selectApplet();
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(n));
    TEST_ASSERT_EQUAL_HEX8(0x79, g_rsp[0]);  // version tag
    // No challenge tag (0x74) when unlocked.
    const uint8_t* v = nullptr; size_t vl = 0;
    // scan for tag 0x74 absence
    bool hasChal = false;
    size_t p = 0; int len = n - 2;
    while ((int)p + 2 <= len) { uint8_t t = g_rsp[p]; uint8_t l = g_rsp[p+1]; if (t==0x74) hasChal=true; p += 2 + l; }
    TEST_ASSERT_FALSE(hasChal);
    (void)v; (void)vl;
}

static void test_put_name_mapping_and_reject_long() {
    selectApplet();
    uint8_t secret[20]; memset(secret, 0xAA, sizeof(secret));
    // "60/ACME:bob": period 60, issuer ACME, account bob. TOTP|SHA1, 6 digits.
    int n = putCred("60/ACME:bob", 0x21, 6, secret, sizeof(secret));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(n));
    TEST_ASSERT_TRUE(g_entries[0].used);
    TEST_ASSERT_EQUAL_UINT32(60, g_entries[0].period);
    TEST_ASSERT_EQUAL_STRING("ACME", g_entries[0].issuer);
    TEST_ASSERT_EQUAL_STRING("bob", g_entries[0].name);

    // The whole YKOATH name holds 64 characters.
    char name[OATH_META_NAME_MAX + 2];
    memset(name, 'a', sizeof(name) - 1);
    name[sizeof(name) - 1] = '\0';
    name[0] = 'I'; name[1] = ':';
    n = putCred(name, 0x21, 6, secret, sizeof(secret));
    TEST_ASSERT_EQUAL_HEX16(0x6A80, swOf(n));
    name[OATH_META_NAME_MAX] = '\0';
    n = putCred(name, 0x21, 6, secret, sizeof(secret));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(n));
    TEST_ASSERT_EQUAL_UINT(OATH_META_NAME_MAX - 2, strlen(g_entries[1].name));
    // Type nibble other than HOTP (1) or TOTP (2).
    n = putCred("T:odd", 0x31, 6, secret, sizeof(secret));
    TEST_ASSERT_EQUAL_HEX16(0x6A80, swOf(n));
}

static void test_list_framing() {
    selectApplet();
    uint8_t secret[10]; memset(secret, 1, sizeof(secret));
    putCred("Example:alice", 0x21, 6, secret, sizeof(secret));  // TOTP SHA1
    uint8_t apdu[] = {0x00, 0xA1, 0x00, 0x00, 0x00};
    int n = send(apdu, sizeof(apdu));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(n));
    TEST_ASSERT_EQUAL_HEX8(0x72, g_rsp[0]);           // list entry tag
    TEST_ASSERT_EQUAL_HEX8(0x21, g_rsp[2]);           // type|algo = TOTP|SHA1
}

// Sends an APDU built from a header and a raw data field.
static int sendData(uint8_t ins, uint8_t p1, uint8_t p2, const uint8_t* data, size_t len) {
    uint8_t apdu[300] = {0x00, ins, p1, p2, static_cast<uint8_t>(len)};
    memcpy(apdu + 5, data, len);
    apdu[5 + len] = 0x00;
    return send(apdu, 6 + len);
}

static size_t tlv(uint8_t* out, uint8_t tag, const void* val, size_t len) {
    out[0] = tag; out[1] = static_cast<uint8_t>(len);
    memcpy(out + 2, val, len);
    return 2 + len;
}

static int calculate(const char* name, uint8_t p2, size_t chalLen) {
    uint8_t data[96]; size_t p = 0;
    uint8_t chal[8] = {0, 0, 0, 0, 0, 0, 0, 1};
    p += tlv(data + p, 0x71, name, strlen(name));
    p += tlv(data + p, 0x74, chal, chalLen);
    return sendData(0xA2, 0x00, p2, data, p);
}

static FakeEntry* findEntry(const char* name) {
    for (auto& e : g_entries) if (e.used && strcmp(e.name, name) == 0) return &e;
    return nullptr;
}

static void test_calculate_touch_requires_confirmation() {
    selectApplet();
    // PUT in the specification wire format: property tag 78 followed directly
    // by the property byte (02 = require touch), no length.
    uint8_t secret[10]; memset(secret, 4, sizeof(secret));
    uint8_t key[12] = {0x21, 6};
    memcpy(key + 2, secret, sizeof(secret));
    uint8_t data[64]; size_t p = 0;
    p += tlv(data + p, 0x71, "Site:dave", 9);
    p += tlv(data + p, 0x73, key, sizeof(key));
    data[p++] = 0x78; data[p++] = 0x02;
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(sendData(0x01, 0, 0, data, p)));
    TEST_ASSERT_EQUAL_HEX8(0x01, findEntry("dave")->flags);

    // The command waits for the answer; refused or timed out is 6982.
    g_confirmAnswer = false;
    int n = calculate("Site:dave", 0x01, 8);
    TEST_ASSERT_EQUAL_HEX16(0x6982, swOf(n));
    TEST_ASSERT_EQUAL(OATH_CONFIRM_CODE, g_confirmReason);
    TEST_ASSERT_EQUAL_STRING("Site:dave", g_confirmName.c_str());

    g_confirmAnswer = true;
    n = calculate("Site:dave", 0x01, 8);
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(n));
    TEST_ASSERT_EQUAL_HEX8(0x76, g_rsp[0]);
    TEST_ASSERT_EQUAL_INT(2, g_confirmCalls);

    // CALCULATE ALL marks the account and asks nothing.
    const uint8_t all[] = {0x74, 0x08, 0, 0, 0, 0, 0, 0, 0, 1};
    n = sendData(0xA4, 0x00, 0x01, all, sizeof(all));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(n));
    const uint8_t touchTag[] = {0x7C, 0x01, 0x06};
    TEST_ASSERT_EQUAL_HEX8_ARRAY(touchTag, g_rsp + 11, sizeof(touchTag));
    TEST_ASSERT_EQUAL_INT(2, g_confirmCalls);

    // An account replaced on the badge during the prompt gets no code.
    g_duringConfirm = [] { strcpy(findEntry("dave")->name, "mallory"); };
    TEST_ASSERT_EQUAL_HEX16(0x6984, swOf(calculate("Site:dave", 0x01, 8)));
}

// Refused data is 6A80, a full store 6A84, a storage error 6F00.
static void test_put_status_words() {
    selectApplet();
    uint8_t secret[126]; memset(secret, 4, sizeof(secret));
    TEST_ASSERT_EQUAL_HEX16(0x6A80, swOf(putCred("10/A:short", 0x21, 6, secret, 10)));
    TEST_ASSERT_EQUAL_HEX16(0x6A80, swOf(putCred("A:digits", 0x21, 9, secret, 10)));
    TEST_ASSERT_EQUAL_HEX16(0x6A80, swOf(putCred("A:secret", 0x23, 6, secret, 65)));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(putCred("A:a", 0x21, 6, secret, 10)));

    // RENAME to a period the store refuses.
    uint8_t data[200]; size_t p = 0;
    p += tlv(data + p, 0x71, "A:a", 3);
    p += tlv(data + p, 0x71, "10/A:a", 6);
    TEST_ASSERT_EQUAL_HEX16(0x6A80, swOf(sendData(0x05, 0, 0, data, p)));

    // Two-byte lengths (81 nn): accepted, a secret above the limit is refused.
    uint8_t key[128] = {0x23, 6};
    p = tlv(data, 0x71, "A:long", 6);
    data[p++] = 0x73; data[p++] = 0x81; data[p++] = 12;
    memcpy(data + p, key, 12); p += 12;
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(sendData(0x01, 0, 0, data, p)));
    TEST_ASSERT_EQUAL_UINT8(10, findEntry("long")->secretLen);
    p = tlv(data, 0x71, "A:over", 6);
    data[p++] = 0x73; data[p++] = 0x81; data[p++] = sizeof(key);
    memcpy(data + p, key, sizeof(key)); p += sizeof(key);
    TEST_ASSERT_EQUAL_HEX16(0x6A80, swOf(sendData(0x01, 0, 0, data, p)));
    // A length that ends the data or exceeds it.
    const uint8_t cut[] = {0x71, 0x01, 'a', 0x73, 0x81};
    TEST_ASSERT_EQUAL_HEX16(0x6A80, swOf(sendData(0x01, 0, 0, cut, sizeof(cut))));
    const uint8_t beyond[] = {0x71, 0x01, 'a', 0x73, 0x81, 0x80, 0x21, 0x06};
    TEST_ASSERT_EQUAL_HEX16(0x6A80, swOf(sendData(0x01, 0, 0, beyond, sizeof(beyond))));

    g_putOk = false;
    TEST_ASSERT_EQUAL_HEX16(0x6F00, swOf(putCred("A:b", 0x21, 6, secret, 10)));
    g_putOk = true;
    for (auto& e : g_entries) e.used = true;
    TEST_ASSERT_EQUAL_HEX16(0x6A84, swOf(putCred("A:b", 0x21, 6, secret, 10)));
}

// ykman deletes an account that answers 6581 (memory failure) five times.
static void test_failed_calculation_never_answers_memory_failure() {
    selectApplet();
    uint8_t secret[10]; memset(secret, 4, sizeof(secret));
    putCred("Site:dave", 0x21, 6, secret, sizeof(secret));
    g_calculateOk = false;
    TEST_ASSERT_EQUAL_HEX16(0x6F00, swOf(calculate("Site:dave", 0x01, 8)));
    const uint8_t all[] = {0x74, 0x08, 0, 0, 0, 0, 0, 0, 0, 1};
    TEST_ASSERT_EQUAL_HEX16(0x6F00, swOf(sendData(0xA4, 0x00, 0x01, all, sizeof(all))));
}

// One unreadable account is left out; the others keep their codes.
static void test_calculate_all_skips_an_unreadable_account() {
    selectApplet();
    uint8_t secret[10]; memset(secret, 4, sizeof(secret));
    putCred("A:a", 0x21, 6, secret, sizeof(secret));
    putCred("B:b", 0x21, 6, secret, sizeof(secret));
    putCred("C:c", 0x21, 6, secret, sizeof(secret));
    g_brokenSlot = 1;
    const uint8_t all[] = {0x74, 0x08, 0, 0, 0, 0, 0, 0, 0, 1};
    const int n = sendData(0xA4, 0x00, 0x01, all, sizeof(all));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(n));
    const std::string answer(reinterpret_cast<char*>(g_rsp), n);
    TEST_ASSERT_EQUAL_INT(2 * (5 + 7) + 2, n);
    TEST_ASSERT_TRUE(answer.find("A:a") != std::string::npos && answer.find("C:c") != std::string::npos);
    TEST_ASSERT_TRUE(answer.find("B:b") == std::string::npos);
    TEST_ASSERT_EQUAL(FEEDBACK_FAILED, g_reports.at(0).result);
    TEST_ASSERT_EQUAL_HEX16(0x6F00, swOf(calculate("B:b", 0x01, 8)));
    // It stays in the list, and an account that needs a touch is an answer too.
    const uint8_t list[] = {0x00, 0xA1, 0x00, 0x00};
    const int listed = send(list, sizeof(list));
    TEST_ASSERT_TRUE(std::string(reinterpret_cast<char*>(g_rsp), listed).find("B:b") != std::string::npos);
    g_calculateOk = false;
    TEST_ASSERT_EQUAL_HEX16(0x6F00, swOf(sendData(0xA4, 0x00, 0x01, all, sizeof(all))));
    findEntry("c")->flags = 0x01;
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(sendData(0xA4, 0x00, 0x01, all, sizeof(all))));
}

static void test_put_optional_fields_any_order() {
    selectApplet();
    uint8_t key[12] = {0x11, 6};  // HOTP SHA1
    memset(key + 2, 7, 10);
    const uint8_t imf[4] = {0, 0, 0, 5};
    // HOTP: IMF before the property (order used by Yubico's library).
    uint8_t data[64]; size_t p = 0;
    p += tlv(data + p, 0x71, "H:imf", 5);
    p += tlv(data + p, 0x73, key, sizeof(key));
    p += tlv(data + p, 0x7A, imf, sizeof(imf));
    data[p++] = 0x78; data[p++] = 0x02;
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(sendData(0x01, 0, 0, data, p)));
    TEST_ASSERT_EQUAL_UINT64(5, g_lastCounter);
    TEST_ASSERT_EQUAL_HEX8(0x01, findEntry("imf")->flags);

    // Property before the IMF (order of the specification table).
    p = 0;
    p += tlv(data + p, 0x71, "H:imf2", 6);
    p += tlv(data + p, 0x73, key, sizeof(key));
    data[p++] = 0x78; data[p++] = 0x02;
    p += tlv(data + p, 0x7A, imf, sizeof(imf));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(sendData(0x01, 0, 0, data, p)));
    TEST_ASSERT_EQUAL_UINT64(5, g_lastCounter);

    // Truncated property field, unknown tag, unsupported property bit.
    p = 0;
    p += tlv(data + p, 0x71, "H:bad", 5);
    p += tlv(data + p, 0x73, key, sizeof(key));
    data[p++] = 0x78;
    TEST_ASSERT_EQUAL_HEX16(0x6A80, swOf(sendData(0x01, 0, 0, data, p)));
    data[p - 1] = 0x7D; data[p++] = 0x00;
    TEST_ASSERT_EQUAL_HEX16(0x6A80, swOf(sendData(0x01, 0, 0, data, p)));
    data[p - 2] = 0x78; data[p - 1] = 0x01;
    TEST_ASSERT_EQUAL_HEX16(0x6A80, swOf(sendData(0x01, 0, 0, data, p)));
    TEST_ASSERT_NULL(findEntry("bad"));
}

static void test_calculate_full_and_hotp_without_challenge() {
    selectApplet();
    uint8_t secret[10]; memset(secret, 2, sizeof(secret));
    putCred("F:full", 0x21, 6, secret, sizeof(secret));
    putCred("F:hotp", 0x11, 8, secret, sizeof(secret));

    int n = calculate("F:full", 0x00, 8);  // P2=00: full response
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(n));
    TEST_ASSERT_EQUAL_HEX8(0x75, g_rsp[0]);
    TEST_ASSERT_EQUAL_HEX8(21, g_rsp[1]);
    TEST_ASSERT_EQUAL_HEX8(6, g_rsp[2]);
    TEST_ASSERT_EQUAL_HEX8(0x10, g_rsp[3]);

    n = calculate("F:full", 0x01, 8);  // truncated: offset 0x23 & 0x0F = 3
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(n));
    const uint8_t trunc[] = {0x76, 5, 6, 0x13, 0x14, 0x15, 0x16};
    TEST_ASSERT_EQUAL_HEX8_ARRAY(trunc, g_rsp, sizeof(trunc));

    TEST_ASSERT_EQUAL_HEX16(0x6A80, swOf(calculate("F:full", 0x01, 0)));
    n = calculate("F:hotp", 0x01, 0);  // HOTP: empty challenge
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(n));
    TEST_ASSERT_EQUAL_HEX8(8, g_rsp[2]);
}

static void test_name_round_trip_and_replace() {
    selectApplet();
    uint8_t secret[10]; memset(secret, 3, sizeof(secret));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(putCred("30/x:y", 0x21, 6, secret, sizeof(secret))));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(calculate("30/x:y", 0x01, 8)));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(calculate("x:y", 0x01, 8)));
    // HOTP names carry no period: "7/z" is the label.
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(putCred("7/z", 0x11, 6, secret, sizeof(secret))));
    TEST_ASSERT_NOT_NULL(findEntry("7/z"));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(calculate("7/z", 0x01, 0)));

    // A name of the full 64 characters is found again by CALCULATE.
    const char* longName = "60/Issuer:account-name-that-fills-the-whole-ykoath-name-limit-64";
    TEST_ASSERT_EQUAL_UINT(OATH_META_NAME_MAX, strlen(longName));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(putCred(longName, 0x21, 6, secret, sizeof(secret))));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(calculate(longName, 0x01, 8)));

    // Same label at two issuers: two credentials. Same issuer: replaced.
    putCred("GitHub:alice", 0x21, 6, secret, sizeof(secret));
    putCred("GitLab:alice", 0x21, 6, secret, sizeof(secret));
    putCred("GitLab:alice", 0x21, 8, secret, sizeof(secret));
    int count = 0;
    for (auto& e : g_entries) if (e.used && strcmp(e.name, "alice") == 0) count++;
    TEST_ASSERT_EQUAL_INT(2, count);

    // RENAME (INS 05): 71 old name, 71 new name.
    uint8_t data[64]; size_t p = 0;
    p += tlv(data + p, 0x71, "GitLab:alice", 12);
    p += tlv(data + p, 0x71, "60/GitLab:bob", 13);
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(sendData(0x05, 0, 0, data, p)));
    TEST_ASSERT_EQUAL_UINT32(60, findEntry("bob")->period);
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(calculate("60/GitLab:bob", 0x01, 8)));
    TEST_ASSERT_EQUAL_HEX16(0x6984, swOf(sendData(0x05, 0, 0, data, p)));
}

static void test_list_holds_every_credential() {
    selectApplet();
    uint8_t secret[10]; memset(secret, 4, sizeof(secret));
    for (int i = 0; i < CAP; i++) {
        char nm[64];
        snprintf(nm, sizeof(nm), "300/Issuer-%03d-xxxxxxxxxxxxxxxxxxxx:account-%03d-xxx", i, i);
        TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(putCred(nm, 0x21, 6, secret, sizeof(secret))));
    }
    uint8_t all[OATH_MAX_CREDENTIALS * 140]; size_t total = 0;
    uint8_t list[] = {0x00, 0xA1, 0x00, 0x00, 0x00};
    int n = send(list, sizeof(list));
    while (true) {
        memcpy(all + total, g_rsp, n - 2); total += n - 2;
        if (g_rsp[n - 2] != 0x61) break;
        uint8_t sr[] = {0x00, 0xA5, 0x00, 0x00, 0x00};
        n = send(sr, sizeof(sr));
    }
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(n));
    int entries = 0;
    for (size_t p = 0; p + 2 <= total; p += 2 + all[p + 1]) entries += all[p] == 0x72;
    TEST_ASSERT_EQUAL_INT(CAP, entries);
}

static void test_calculate_all_totp_and_hotp() {
    selectApplet();
    uint8_t secret[10]; memset(secret, 3, sizeof(secret));
    putCred("T:t", 0x21, 6, secret, sizeof(secret));  // TOTP
    putCred("H:h", 0x11, 6, secret, sizeof(secret));  // HOTP
    uint8_t data[16]; size_t p = 0;
    uint8_t chal[8] = {0, 0, 0, 0, 0, 0, 0, 2};
    data[p++] = 0x74; data[p++] = 8; memcpy(data + p, chal, 8); p += 8;
    uint8_t apdu[32] = {0x00, 0xA4, 0x00, 0x01, static_cast<uint8_t>(p)};
    memcpy(apdu + 5, data, p); apdu[5 + p] = 0x00;
    int n = send(apdu, 5 + p + 1);
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(n));
    // Expect a 0x76 (TOTP) and a 0x77 (HOTP marker) somewhere in the payload.
    bool has76 = false, has77 = false;
    for (int i = 0; i < n - 2; i++) { if (g_rsp[i] == 0x76) has76 = true; if (g_rsp[i] == 0x77) has77 = true; }
    TEST_ASSERT_TRUE(has76);
    TEST_ASSERT_TRUE(has77);
}

static void test_delete_missing() {
    selectApplet();
    const char* name = "Nope:x";
    uint8_t data[16]; size_t p = 0;
    data[p++] = 0x71; data[p++] = strlen(name); memcpy(data + p, name, strlen(name)); p += strlen(name);
    uint8_t apdu[32] = {0x00, 0x02, 0x00, 0x00, static_cast<uint8_t>(p)};
    memcpy(apdu + 5, data, p);
    int n = send(apdu, 5 + p);
    TEST_ASSERT_EQUAL_HEX16(0x6984, swOf(n));
}

static void test_send_remaining_chaining() {
    selectApplet();
    uint8_t secret[10]; memset(secret, 4, sizeof(secret));
    // Fill entries with long names so a LIST overflows one 255-byte window.
    for (int i = 0; i < 8; i++) {
        char nm[40];
        snprintf(nm, sizeof(nm), "Issuer%d:accountlong%d", i, i);
        putCred(nm, 0x21, 6, secret, sizeof(secret));
    }
    // LIST with a small Le forces chaining.
    uint8_t apdu[] = {0x00, 0xA1, 0x00, 0x00, 0x40};  // Le = 64
    int n = send(apdu, sizeof(apdu));
    TEST_ASSERT_EQUAL_HEX8(0x61, g_rsp[n - 2]);  // 61xx: more data

    // Drain via SEND REMAINING (INS A5).
    int guard = 0;
    uint16_t sw = 0;
    do {
        uint8_t sr[] = {0x00, 0xA5, 0x00, 0x00, 0x40};
        n = send(sr, sizeof(sr));
        sw = swOf(n);
        guard++;
    } while (g_rsp[n - 2] == 0x61 && guard < 20);
    TEST_ASSERT_EQUAL_HEX16(0x9000, sw);
}

static void test_access_key_validate_flow() {
    // Set an access key directly, then SELECT should report locked and gate LIST.
    uint8_t key[16]; memset(key, 0x5A, 16);
    fkAkeySet(key);
    int n = selectApplet();
    // Locked SELECT carries a challenge (0x74).
    const uint8_t* chal = nullptr; size_t chalLen = 0;
    {
        size_t p = 0; int len = n - 2;
        while ((int)p + 2 <= len) {
            uint8_t t = g_rsp[p]; uint8_t l = g_rsp[p+1];
            if (t == 0x74) { chal = &g_rsp[p + 2]; chalLen = l; }
            p += 2 + l;
        }
    }
    TEST_ASSERT_NOT_NULL(chal);
    TEST_ASSERT_EQUAL_size_t(8, chalLen);
    uint8_t selChal[8]; memcpy(selChal, chal, 8);

    // LIST before VALIDATE is refused.
    uint8_t list[] = {0x00, 0xA1, 0x00, 0x00, 0x00};
    n = send(list, sizeof(list));
    TEST_ASSERT_EQUAL_HEX16(0x6982, swOf(n));

    // VALIDATE: 75 HMAC(key, selChal), 74 hostChallenge.
    uint8_t proof[20];
    fkHmac(key, 16, selChal, 8, proof);
    uint8_t hostChal[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    uint8_t data[48]; size_t p = 0;
    data[p++] = 0x75; data[p++] = 20; memcpy(data + p, proof, 20); p += 20;
    data[p++] = 0x74; data[p++] = 8; memcpy(data + p, hostChal, 8); p += 8;
    uint8_t apdu[64] = {0x00, 0xA3, 0x00, 0x00, static_cast<uint8_t>(p)};
    memcpy(apdu + 5, data, p); apdu[5 + p] = 0x00;
    n = send(apdu, 5 + p + 1);
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(n));
    TEST_ASSERT_EQUAL_HEX8(0x75, g_rsp[0]);  // reply proof

    // Now LIST is allowed.
    n = send(list, sizeof(list));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(n));
}

static size_t selectChallenge(uint8_t out[8]) {
    int n = selectApplet();
    size_t p = 0, found = 0;
    while ((int)p + 2 <= n - 2) {
        if (g_rsp[p] == 0x74) { memcpy(out, g_rsp + p + 2, 8); found = g_rsp[p + 1]; }
        p += 2 + g_rsp[p + 1];
    }
    return found;
}

static int validate(const uint8_t key[16], const uint8_t chal[8], bool corrupt) {
    uint8_t proof[20];
    fkHmac(key, 16, chal, 8, proof);
    if (corrupt) proof[0] ^= 1;
    uint8_t hostChal[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    uint8_t data[48]; size_t p = 0;
    p += tlv(data + p, 0x75, proof, 20);
    p += tlv(data + p, 0x74, hostChal, 8);
    return sendData(0xA3, 0, 0, data, p);
}

static void test_access_key_attempts_and_status_words() {
    // VALIDATE without an access key: authentication not enabled.
    selectApplet();
    uint8_t chal[8] = {};
    const uint8_t noKey[16] = {};
    TEST_ASSERT_EQUAL_HEX16(0x6984, swOf(validate(noKey, chal, false)));

    // SET CODE with a wrong proof: response does not match.
    uint8_t key[16]; memset(key, 0x5A, 16);
    uint8_t keyTlv[17] = {0x21};
    memcpy(keyTlv + 1, key, 16);
    uint8_t proof[20];
    fkHmac(key, 16, chal, 8, proof);
    proof[0] ^= 1;
    uint8_t data[64]; size_t p = 0;
    p += tlv(data + p, 0x73, keyTlv, sizeof(keyTlv));
    p += tlv(data + p, 0x74, chal, 8);
    p += tlv(data + p, 0x75, proof, 20);
    TEST_ASSERT_EQUAL_HEX16(0x6984, swOf(sendData(0x03, 0, 0, data, p)));
    TEST_ASSERT_FALSE(g_hasAkey);

    // Two VALIDATE attempts per SELECT challenge: the right password works
    // after a stale remembered one.
    fkAkeySet(key);
    TEST_ASSERT_EQUAL_size_t(8, selectChallenge(chal));
    TEST_ASSERT_EQUAL_HEX16(0x6A80, swOf(validate(key, chal, true)));
    uint8_t list[] = {0x00, 0xA1, 0x00, 0x00, 0x00};
    TEST_ASSERT_EQUAL_HEX16(0x6982, swOf(send(list, sizeof(list))));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(validate(key, chal, false)));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(send(list, sizeof(list))));
    // A proof is accepted once.
    TEST_ASSERT_EQUAL_HEX16(0x6985, swOf(validate(key, chal, false)));

    TEST_ASSERT_EQUAL_size_t(8, selectChallenge(chal));
    TEST_ASSERT_EQUAL_HEX16(0x6A80, swOf(validate(key, chal, true)));
    TEST_ASSERT_EQUAL_HEX16(0x6A80, swOf(validate(key, chal, true)));
    TEST_ASSERT_EQUAL_HEX16(0x6985, swOf(validate(key, chal, false)));
    TEST_ASSERT_EQUAL_HEX16(0x6982, swOf(send(list, sizeof(list))));
}

static void test_send_remaining_needs_session() {
    selectApplet();
    uint8_t secret[10]; memset(secret, 4, sizeof(secret));
    for (int i = 0; i < 8; i++) {
        char nm[40];
        snprintf(nm, sizeof(nm), "Issuer%d:account%d", i, i);
        putCred(nm, 0x21, 6, secret, sizeof(secret));
    }
    uint8_t key[16]; memset(key, 0x5A, 16);
    fkAkeySet(key);
    uint8_t chal[8];
    selectChallenge(chal);
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(validate(key, chal, false)));
    uint8_t list[] = {0x00, 0xA1, 0x00, 0x00, 0x20};
    int n = send(list, sizeof(list));
    TEST_ASSERT_EQUAL_HEX8(0x61, g_rsp[n - 2]);

    // A new SELECT drops the remainder; SEND REMAINING needs a session.
    selectChallenge(chal);
    uint8_t sr[] = {0x00, 0xA5, 0x00, 0x00, 0x00};
    TEST_ASSERT_EQUAL_HEX16(0x6982, swOf(send(sr, sizeof(sr))));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(validate(key, chal, false)));
    TEST_ASSERT_EQUAL_HEX16(0x6985, swOf(send(sr, sizeof(sr))));
}

static void test_reset() {
    selectApplet();
    uint8_t secret[10]; memset(secret, 5, sizeof(secret));
    putCred("A:a", 0x21, 6, secret, sizeof(secret));
    uint8_t apdu[] = {0x00, 0x04, 0xDE, 0xAD};
    int n = send(apdu, sizeof(apdu));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(n));
    TEST_ASSERT_FALSE(g_entries[0].used);
}

// A credential that a failed erase leaves stays behind the access key.
static void test_failed_reset_keeps_the_access_key() {
    selectApplet();
    uint8_t secret[10]; memset(secret, 5, sizeof(secret));
    putCred("A:a", 0x21, 6, secret, sizeof(secret));
    const uint8_t key[16] = {1};
    fkAkeySet(key);
    selectApplet();
    g_wipeOk = false;
    const uint8_t reset[] = {0x00, 0x04, 0xDE, 0xAD};
    TEST_ASSERT_EQUAL_HEX16(0x6F00, swOf(send(reset, sizeof(reset))));
    TEST_ASSERT_TRUE(g_hasAkey);
    const uint8_t list[] = {0x00, 0xA1, 0x00, 0x00};
    TEST_ASSERT_EQUAL_HEX16(0x6982, swOf(send(list, sizeof(list))));
}

static void test_unreadable_access_key_keeps_the_applet_closed() {
    g_akeyReadable = false;
    const uint8_t select[] = {0x00, 0xA4, 0x04, 0x00, 0x07, 0xA0, 0x00, 0x00, 0x05, 0x27, 0x21, 0x01};
    TEST_ASSERT_EQUAL_HEX16(0x6F00, swOf(send(select, sizeof(select))));
    const uint8_t list[] = {0x00, 0xA1, 0x00, 0x00};
    TEST_ASSERT_EQUAL_HEX16(0x6982, swOf(send(list, sizeof(list))));
}

static void test_reset_needs_confirmation() {
    selectApplet();
    uint8_t secret[10]; memset(secret, 5, sizeof(secret));
    putCred("A:a", 0x21, 6, secret, sizeof(secret));
    const uint8_t wrongP1P2[] = {0x00, 0x04, 0x00, 0x00};
    TEST_ASSERT_EQUAL_HEX16(0x6A80, swOf(send(wrongP1P2, sizeof(wrongP1P2))));
    TEST_ASSERT_EQUAL_INT(0, g_confirmCalls);
    g_confirmAnswer = false;
    const uint8_t reset[] = {0x00, 0x04, 0xDE, 0xAD};
    TEST_ASSERT_EQUAL_HEX16(0x6985, swOf(send(reset, sizeof(reset))));
    TEST_ASSERT_EQUAL_INT(1, g_confirmCalls);
    TEST_ASSERT_EQUAL(OATH_CONFIRM_RESET, g_confirmReason);
    TEST_ASSERT_NOT_NULL(findEntry("a"));
}

static int renameCred(const char* from, const char* to) {
    uint8_t data[2 * (2 + OATH_META_NAME_MAX)]; size_t p = 0;
    p += tlv(data + p, 0x71, from, strlen(from));
    p += tlv(data + p, 0x71, to, strlen(to));
    return sendData(0x05, 0, 0, data, p);
}

static int deleteCred(const char* name) {
    uint8_t data[2 + OATH_META_NAME_MAX];
    return sendData(0x02, 0, 0, data, tlv(data, 0x71, name, strlen(name)));
}

static void expectPrompt(int calls, oath_confirm_t reason, const char* name, const char* newName = "") {
    TEST_ASSERT_EQUAL_INT(calls, g_confirmCalls);
    TEST_ASSERT_EQUAL(reason, g_confirmReason);
    TEST_ASSERT_EQUAL_STRING(name, g_confirmName.c_str());
    TEST_ASSERT_EQUAL_STRING(newName, g_confirmNewName.c_str());
}

static void test_rename_needs_confirmation() {
    selectApplet();
    uint8_t secret[10]; memset(secret, 5, sizeof(secret));
    putCred("Bank:alice", 0x21, 6, secret, sizeof(secret));
    putCred("Bank:carol", 0x21, 6, secret, sizeof(secret));
    // Nothing to rename, a taken name and an invalid period ask nothing.
    TEST_ASSERT_EQUAL_HEX16(0x6984, swOf(renameCred("Bank:nobody", "Bank:bob")));
    TEST_ASSERT_EQUAL_HEX16(0x6A80, swOf(renameCred("Bank:alice", "Bank:carol")));
    TEST_ASSERT_EQUAL_HEX16(0x6A80, swOf(renameCred("Bank:alice", "7/Bank:alice")));
    TEST_ASSERT_EQUAL_INT(0, g_confirmCalls);

    g_confirmAnswer = false;
    TEST_ASSERT_EQUAL_HEX16(0x6985, swOf(renameCred("Bank:alice", "GitHub:bob")));
    expectPrompt(1, OATH_CONFIRM_RENAME, "Bank:alice", "GitHub:bob");
    TEST_ASSERT_NOT_NULL(findEntry("alice"));
    g_confirmAnswer = true;
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(renameCred("Bank:alice", "GitHub:bob")));
    TEST_ASSERT_EQUAL_INT(2, g_confirmCalls);
    TEST_ASSERT_NOT_NULL(findEntry("bob"));

    // The badge gives the new name to another account during the prompt.
    g_duringConfirm = [] { strcpy(findEntry("carol")->name, "dave"); };
    TEST_ASSERT_EQUAL_HEX16(0x6A80, swOf(renameCred("GitHub:bob", "Bank:dave")));
    TEST_ASSERT_NOT_NULL(findEntry("bob"));
}

static void test_delete_needs_confirmation() {
    selectApplet();
    uint8_t secret[10]; memset(secret, 5, sizeof(secret));
    putCred("Bank:alice", 0x21, 6, secret, sizeof(secret));
    putCred("60/Bank:bob", 0x21, 6, secret, sizeof(secret));
    TEST_ASSERT_EQUAL_HEX16(0x6984, swOf(deleteCred("Bank:nobody")));
    TEST_ASSERT_EQUAL_INT(0, g_confirmCalls);

    // Declined or not answered in time.
    g_confirmAnswer = false;
    g_reports.clear();
    TEST_ASSERT_EQUAL_HEX16(0x6985, swOf(deleteCred("30/Bank:alice")));
    expectPrompt(1, OATH_CONFIRM_DELETE, "Bank:alice");
    TEST_ASSERT_NOT_NULL(findEntry("alice"));
    TEST_ASSERT_EQUAL_size_t(1, g_reports.size());

    // Every account asks on its own.
    g_confirmAnswer = true;
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(deleteCred("Bank:alice")));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(deleteCred("60/Bank:bob")));
    expectPrompt(3, OATH_CONFIRM_DELETE, "60/Bank:bob");
    TEST_ASSERT_NULL(findEntry("alice"));
    TEST_ASSERT_NULL(findEntry("bob"));

    // Another account takes the slot during the prompt.
    putCred("Bank:erin", 0x21, 6, secret, sizeof(secret));
    g_duringConfirm = [] { strcpy(findEntry("erin")->name, "other"); };
    TEST_ASSERT_EQUAL_HEX16(0x6984, swOf(deleteCred("Bank:erin")));
    TEST_ASSERT_NOT_NULL(findEntry("other"));
}

static void test_replacing_an_account_needs_confirmation() {
    selectApplet();
    uint8_t first[10]; memset(first, 5, sizeof(first));
    uint8_t second[10]; memset(second, 6, sizeof(second));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(putCred("Bank:alice", 0x21, 6, first, sizeof(first))));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(putCred("Shop:alice", 0x21, 6, first, sizeof(first))));
    // An invalid request asks nothing.
    TEST_ASSERT_EQUAL_HEX16(0x6A80, swOf(putCred("Bank:alice", 0x21, 9, second, sizeof(second))));
    TEST_ASSERT_EQUAL_INT(0, g_confirmCalls);

    // The period and the type do not tell accounts apart.
    g_confirmAnswer = false;
    TEST_ASSERT_EQUAL_HEX16(0x6985, swOf(putCred("60/Bank:alice", 0x21, 6, second, sizeof(second))));
    expectPrompt(1, OATH_CONFIRM_REPLACE, "Bank:alice");
    TEST_ASSERT_EQUAL_HEX16(0x6985, swOf(putCred("Bank:alice", 0x11, 6, second, sizeof(second))));
    TEST_ASSERT_EQUAL_INT(2, g_confirmCalls);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(first, g_entries[0].secret, sizeof(first));
    TEST_ASSERT_EQUAL_UINT32(30, g_entries[0].period);

    g_confirmAnswer = true;
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(putCred("Bank:alice", 0x21, 6, second, sizeof(second))));
    TEST_ASSERT_EQUAL_INT(3, g_confirmCalls);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(second, g_entries[0].secret, sizeof(second));

    // Challenge-response entries are never replaced.
    g_entries[0].type = 2;
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(putCred("Bank:alice", 0x21, 6, first, sizeof(first))));
    TEST_ASSERT_EQUAL_INT(3, g_confirmCalls);
}

static int setCode(uint8_t fill) {
    uint8_t keyTlv[17] = {0x21};
    memset(keyTlv + 1, fill, 16);
    const uint8_t chal[8] = {};
    uint8_t proof[20];
    fkHmac(keyTlv + 1, 16, chal, 8, proof);
    uint8_t data[64]; size_t p = 0;
    p += tlv(data + p, 0x73, keyTlv, sizeof(keyTlv));
    p += tlv(data + p, 0x74, chal, 8);
    p += tlv(data + p, 0x75, proof, 20);
    return sendData(0x03, 0, 0, data, p);
}

static void test_first_access_key_needs_confirmation() {
    selectApplet();
    g_confirmAnswer = false;
    TEST_ASSERT_EQUAL_HEX16(0x6985, swOf(setCode(0x5A)));
    TEST_ASSERT_EQUAL(OATH_CONFIRM_FIRST_KEY, g_confirmReason);
    TEST_ASSERT_FALSE(g_hasAkey);
    g_confirmAnswer = true;
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(setCode(0x5A)));
    TEST_ASSERT_TRUE(g_hasAkey);
    // Replacing a stored key in the validated session asks nothing.
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(setCode(0x6B)));
    TEST_ASSERT_EQUAL_INT(2, g_confirmCalls);
    TEST_ASSERT_EQUAL_HEX8(0x6B, g_akey[0]);
}

static void test_failed_validate_limit_on_locked_badge() {
    uint8_t key[16]; memset(key, 0x5A, 16);
    fkAkeySet(key);
    apdu_t a = {};
    a.ins = 0xA3;
    uint8_t chal[8];
    for (int i = 0; i < MAX_LOCKED_VALIDATE_FAILURES; i++) {
        TEST_ASSERT_FALSE(g_applet->refused_while_locked(&a));
        selectChallenge(chal);
        TEST_ASSERT_EQUAL_HEX16(0x6A80, swOf(validate(key, chal, true)));
        g_applet->deselect();
    }
    // Neither SELECT nor a card reset gives new attempts.
    selectChallenge(chal);
    TEST_ASSERT_TRUE(g_applet->refused_while_locked(&a));

    // Unlocked, VALIDATE runs; a success ends the count.
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(validate(key, chal, false)));
    TEST_ASSERT_FALSE(g_applet->refused_while_locked(&a));

    // So does a new lock, which only follows an unlock.
    for (int i = 0; i < MAX_LOCKED_VALIDATE_FAILURES; i++) {
        selectChallenge(chal);
        validate(key, chal, true);
    }
    TEST_ASSERT_TRUE(g_applet->refused_while_locked(&a));
    g_lockCount++;
    TEST_ASSERT_FALSE(g_applet->refused_while_locked(&a));
}

void test_refused_while_locked_depends_on_access_key() {
    const scard_applet_t* applet = oath_applet();
    TEST_ASSERT_NOT_NULL(applet->refused_while_locked);
    TEST_ASSERT_EQUAL(FEEDBACK_SVC_OATH, applet->feedback_service);
    static const bool kKeyStates[] = {false, true};
    // refused without access key, refused with access key
    struct Case { uint8_t ins, p1; uint16_t lc; bool refusedNoKey; bool refusedKey; };
    static const Case kCases[] = {
        {0xA4, 0x04, 7, false, false},   // SELECT
        {0xA1, 0x00, 0, false, false},   // LIST
        {0xA5, 0x00, 0, false, false},   // SEND REMAINING
        {0xA4, 0x00, 10, true, false},   // CALCULATE ALL
        {0xA2, 0x00, 10, true, false},   // CALCULATE
        {0xA3, 0x00, 22, true, false},   // VALIDATE
        {0x01, 0x00, 20, true, false},   // PUT
        {0x02, 0x00, 5, true, false},    // DELETE
        {0x03, 0x00, 0, true, false},    // SET CODE
        {0x04, 0xDE, 0, true, true},     // RESET needs no access key
    };
    for (const bool keySet : kKeyStates) {
        g_hasAkey = keySet;
        for (const Case& c : kCases) {
            apdu_t a = {};
            a.cla = 0x00; a.ins = c.ins; a.p1 = c.p1; a.lc = c.lc;
            TEST_ASSERT_EQUAL_MESSAGE(keySet ? c.refusedKey : c.refusedNoKey,
                                      applet->refused_while_locked(&a), "INS");
        }
    }
    g_hasAkey = false;
}

// Codes go through the host session (shown once per connection), every other
// operation is reported directly.
static void assertReport(size_t i, feedback_op_t op, feedback_result_t result) {
    TEST_ASSERT_TRUE(i < g_reports.size());
    TEST_ASSERT_EQUAL(op, g_reports[i].op);
    TEST_ASSERT_EQUAL(result, g_reports[i].result);
    TEST_ASSERT_EQUAL(op == FEEDBACK_OP_CODE, g_reports[i].session);
}

// One report per host operation: failed access-key checks, access-key changes,
// codes the host receives or a declined prompt withholds, RESET. Reads and account
// changes (reported by OathStore) report nothing here.
static void test_feedback_reports() {
    selectApplet();
    uint8_t secret[10]; memset(secret, 6, sizeof(secret));
    putCred("Site:erin", 0x21, 6, secret, sizeof(secret));
    uint8_t list[] = {0x00, 0xA1, 0x00, 0x00, 0x00};
    send(list, sizeof(list));
    TEST_ASSERT_EQUAL_size_t(0, g_reports.size());

    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(calculate("Site:erin", 0x01, 8)));
    assertReport(0, FEEDBACK_OP_CODE, FEEDBACK_OK);
    TEST_ASSERT_EQUAL_HEX16(0x6984, swOf(calculate("Site:none", 0x01, 8)));
    assertReport(1, FEEDBACK_OP_CODE, FEEDBACK_FAILED);
    g_entries[0].flags = 0x01;
    g_confirmAnswer = false;
    TEST_ASSERT_EQUAL_HEX16(0x6982, swOf(calculate("Site:erin", 0x01, 8)));
    assertReport(2, FEEDBACK_OP_CODE, FEEDBACK_FAILED);
    g_confirmAnswer = true;
    // CALCULATE ALL reports only when it released a code.
    uint8_t data[16]; size_t p = 0;
    const uint8_t chal[8] = {};
    p += tlv(data + p, 0x74, chal, sizeof(chal));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(sendData(0xA4, 0x00, 0x01, data, p)));
    TEST_ASSERT_EQUAL_size_t(3, g_reports.size());
    g_entries[0].flags = 0;
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(sendData(0xA4, 0x00, 0x01, data, p)));
    assertReport(3, FEEDBACK_OP_CODE, FEEDBACK_OK);

    uint8_t key[16]; memset(key, 0x5A, 16);
    fkAkeySet(key);
    uint8_t selChal[8];
    selectChallenge(selChal);
    TEST_ASSERT_EQUAL_HEX16(0x6A80, swOf(validate(key, selChal, true)));
    assertReport(4, FEEDBACK_OP_VERIFY, FEEDBACK_WRONG);
    selectChallenge(selChal);
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(validate(key, selChal, false)));
    TEST_ASSERT_EQUAL_size_t(5, g_reports.size());
    const uint8_t clearCode[] = {0x00, 0x03, 0x00, 0x00};
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(send(clearCode, sizeof(clearCode))));
    assertReport(5, FEEDBACK_OP_CHANGE_PIN, FEEDBACK_OK);

    const uint8_t reset[] = {0x00, 0x04, 0xDE, 0xAD};
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(send(reset, sizeof(reset))));
    assertReport(6, FEEDBACK_OP_RESET, FEEDBACK_OK);
    TEST_ASSERT_EQUAL_size_t(7, g_reports.size());
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_select_unlocked);
    RUN_TEST(test_put_name_mapping_and_reject_long);
    RUN_TEST(test_list_framing);
    RUN_TEST(test_calculate_touch_requires_confirmation);
    RUN_TEST(test_failed_calculation_never_answers_memory_failure);
    RUN_TEST(test_calculate_all_skips_an_unreadable_account);
    RUN_TEST(test_put_status_words);
    RUN_TEST(test_put_optional_fields_any_order);
    RUN_TEST(test_calculate_full_and_hotp_without_challenge);
    RUN_TEST(test_name_round_trip_and_replace);
    RUN_TEST(test_list_holds_every_credential);
    RUN_TEST(test_calculate_all_totp_and_hotp);
    RUN_TEST(test_delete_missing);
    RUN_TEST(test_send_remaining_chaining);
    RUN_TEST(test_access_key_validate_flow);
    RUN_TEST(test_access_key_attempts_and_status_words);
    RUN_TEST(test_send_remaining_needs_session);
    RUN_TEST(test_reset);
    RUN_TEST(test_failed_reset_keeps_the_access_key);
    RUN_TEST(test_unreadable_access_key_keeps_the_applet_closed);
    RUN_TEST(test_reset_needs_confirmation);
    RUN_TEST(test_rename_needs_confirmation);
    RUN_TEST(test_delete_needs_confirmation);
    RUN_TEST(test_replacing_an_account_needs_confirmation);
    RUN_TEST(test_first_access_key_needs_confirmation);
    RUN_TEST(test_failed_validate_limit_on_locked_badge);
    RUN_TEST(test_refused_while_locked_depends_on_access_key);
    RUN_TEST(test_feedback_reports);
    return UNITY_END();
}
