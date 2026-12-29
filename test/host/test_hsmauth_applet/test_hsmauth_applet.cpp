// Host unit tests for the YubiHSM Auth applet (components/mod_hsmauth):
//   - every command as yubikit sends it, short and chained
//   - the published session key vector of yubikit (with real AES in
//     tools/tests/test_secure_channel.py; here the derivation with the model)
//   - management key and credential password: the attempt is stored before the
//     comparison, 63Cx, deletion of a credential after the last attempt, a
//     blocked management key until RESET
//   - touch flag, asymmetric credentials with receipt and one-time ephemeral key
//   - truncated and malformed TLVs, a full or failing key store
//   - the lock rule
// Run with: pio test -e native

#include <unity.h>

#include <functional>
#include <string>
#include <vector>

#include "../../../components/cdc_scard/src/apdu.cpp"
#include "../../../components/cdc_scard/src/resp_chain.cpp"
#include "../../../components/cdc_scard/src/scp_crypto.cpp"
#define SW_OK HSM_SW_OK
#define SW_LEN HSM_SW_LEN
#define SW_WRONG_P1P2 HSM_SW_WRONG_P1P2
#include "../../../components/mod_hsmauth/src/HsmAuthApplet.cpp"
#undef SW_OK
#undef SW_LEN
#undef SW_WRONG_P1P2
#include "../fakes/KeyStoreFake.h"
#include "../fakes/RandomElement.h"
#include "../fakes/ScpCryptoModel.h"

using cdc::core::KeyStore;
using Data = std::vector<uint8_t>;
namespace hsm = cdc::mod_hsmauth;

extern "C" void log_write(log_level_t, const char*, const char*, ...) {}
static std::vector<feedback_op_t> g_reported;
static int g_lastRemaining = -2;
extern "C" void feedback_report(feedback_service_t, feedback_op_t op, feedback_result_t) { g_reported.push_back(op); }
extern "C" void feedback_report_verify(feedback_service_t, bool, int remaining) { g_lastRemaining = remaining; }

static bool g_userConfirms = true;
static std::vector<std::string> g_prompts;
static bool confirm(hsm::Confirm reason, const char* label) {
    g_prompts.push_back(reason == hsm::Confirm::RESET ? "RESET" : label);
    return g_userConfirms;
}

struct Reply {
    Data data;
    uint16_t sw;
};

static const scard_applet_t* card() { return hsm::applet(confirm); }

static Reply transmit(const Data& apdu) {
    uint8_t resp[258];
    const int n = card()->process_apdu(apdu.data(), apdu.size(), resp, sizeof(resp));
    TEST_ASSERT_GREATER_OR_EQUAL(2, n);
    return {Data(resp, resp + n - 2), static_cast<uint16_t>(resp[n - 2] << 8 | resp[n - 1])};
}

/// Sends a command as the short APDUs of yubikit, with command and response chaining.
static Reply send(uint8_t ins, const Data& data = {}, uint8_t p1 = 0, uint8_t p2 = 0) {
    size_t pos = 0;
    for (; data.size() - pos > 255; pos += 255) {
        Data block = {0x10, ins, p1, p2, 255};
        block.insert(block.end(), data.begin() + pos, data.begin() + pos + 255);
        const Reply r = transmit(block);
        if (r.sw != 0x9000) return r;
    }
    Data last = {0x00, ins, p1, p2};
    if (data.size() > pos) last.push_back(static_cast<uint8_t>(data.size() - pos));
    last.insert(last.end(), data.begin() + pos, data.end());
    last.push_back(0);
    Reply r = transmit(last);
    Data all = r.data;
    while (r.sw >> 8 == 0x61) {
        r = transmit({0x00, 0xC0, 0x00, 0x00, 0x00});
        all.insert(all.end(), r.data.begin(), r.data.end());
    }
    return {all, r.sw};
}

static Data tlv(uint8_t tag, const Data& value) {
    Data out = {tag};
    if (value.size() >= 0x80) out.push_back(0x81);
    out.push_back(static_cast<uint8_t>(value.size()));
    out.insert(out.end(), value.begin(), value.end());
    return out;
}
static Data operator+(Data a, const Data& b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}
static Data text(const std::string& s) { return Data(s.begin(), s.end()); }

static bool g_locked;
extern "C" bool usb_applets_locked(void) { return g_locked; }

static const Data kFactory(16, 0);
static const Data kPassword(16, 'p');
static const Data kWrong(16, 'x');
static const Data kEnc(16, 0xE1);
static const Data kMac(16, 0xA1);

static Data putAes(const std::string& label, bool touch = false, const Data& management = kFactory) {
    return tlv(0x7B, management) + tlv(0x71, text(label)) + tlv(0x74, {38}) + tlv(0x75, kEnc) + tlv(0x76, kMac) +
           tlv(0x73, kPassword) + tlv(0x7A, {static_cast<uint8_t>(touch)});
}
static Data putP256(const std::string& label, const Data& scalar) {
    return tlv(0x7B, kFactory) + tlv(0x71, text(label)) + tlv(0x74, {39}) + tlv(0x7D, scalar) + tlv(0x73, kPassword) +
           tlv(0x7A, {0});
}
static Data calculate(const std::string& label, const Data& password, const Data& context = Data(16, 7)) {
    return tlv(0x71, text(label)) + tlv(0x77, context) + tlv(0x73, password);
}

static void expectSw(uint16_t sw, const Reply& r) { TEST_ASSERT_EQUAL_HEX16(sw, r.sw); }
static void expectData(const Data& expected, const Reply& r) {
    expectSw(0x9000, r);
    TEST_ASSERT_EQUAL(expected.size(), r.data.size());
    if (!expected.empty()) TEST_ASSERT_EQUAL_HEX8_ARRAY(expected.data(), r.data.data(), expected.size());
}

static Data sessionKeys(const Data& context) {
    cdc::scard::ScpSessionKeys keys;
    TEST_ASSERT_TRUE(cdc::scard::scp03SessionKeys(kEnc.data(), kMac.data(), context.data(), &keys));
    const auto* p = reinterpret_cast<const uint8_t*>(&keys);
    return Data(p, p + sizeof(keys));
}

void setUp() {
    keystore_fake::clear();
    s_element.answers = true;
    g_userConfirms = true;
    g_locked = false;
    g_prompts.clear();
    g_reported.clear();
    card()->deselect();
    expectData({0x79, 3, 5, 7, 4}, transmit({0x00, 0xA4, 0x04, 0x00, 0x08, 0xA0, 0, 0, 5, 0x27, 0x21, 7, 1}));
}
void tearDown() {}

static void test_list_and_labels() {
    expectData({}, send(0x05));
    expectSw(0x9000, send(0x01, putAes("aes", true)));
    expectSw(0x6983, send(0x01, putAes("aes")));
    expectData(Data{0x72, 6, 38, 1} + text("aes") + Data{8}, send(0x05));
    expectSw(0x9000, send(0x02, tlv(0x7B, kFactory) + tlv(0x71, text("aes"))));
    expectSw(0x6A82, send(0x02, tlv(0x7B, kFactory) + tlv(0x71, text("aes"))));
    expectData({}, send(0x05));

    expectSw(0x9000, send(0x01, putAes(std::string(64, 'L'))));
    expectSw(0x6A80, send(0x01, putAes(std::string(65, 'L'))));
    expectSw(0x6A80, send(0x01, putAes("")));
    expectSw(0x6A80, send(0x01, putAes(std::string("a\0b", 3))));
}

static void test_capacity_and_long_list() {
    for (int i = 0; i < 32; ++i) expectSw(0x9000, send(0x01, putAes(std::string(60, 'n') + std::to_string(100 + i))));
    expectSw(0x6A84, send(0x01, putAes("one too many")));
    const Reply list = send(0x05);
    expectSw(0x9000, list);
    TEST_ASSERT_EQUAL(32 * (2 + 2 + 63 + 1), list.data.size());
}

static void test_calculate_symmetric() {
    expectSw(0x9000, send(0x01, putAes("aes")));
    const Data context(16, 0x33);
    const Data keys = sessionKeys(context);
    expectData(keys, send(0x03, calculate("aes", kPassword, context)));
    // With the card cryptogram of the HSM.
    uint8_t cryptogram[8];
    TEST_ASSERT_TRUE(cdc::scard::scp03Cryptogram(keys.data() + 16, cdc::scard::ScpCryptogram::Card, context.data(), cryptogram));
    Data response(cryptogram, cryptogram + 8);
    const auto with = [&](const Data& r) {
        return tlv(0x71, text("aes")) + tlv(0x77, context) + tlv(0x78, r) + tlv(0x73, kPassword);
    };
    expectData(keys, send(0x03, with(response)));
    response[7] ^= 1;
    expectSw(0x6A80, send(0x03, with(response)));
    expectSw(0x6A80, send(0x03, with(Data(response.begin(), response.end() - 1))));
    expectSw(0x6A80, send(0x03, calculate("aes", kPassword, Data(15, 1))));
    expectSw(0x6A82, send(0x03, calculate("other", kPassword)));
    // The host challenge comes from the strict source only.
    const Reply challenge = send(0x04, tlv(0x71, text("aes")));
    TEST_ASSERT_EQUAL(8, challenge.data.size());
    TEST_ASSERT_TRUE(challenge.data != send(0x04, tlv(0x71, text("aes"))).data);
    s_element.answers = false;
    expectSw(0x6581, send(0x04, tlv(0x71, text("aes"))));
}

static void test_password_retries() {
    expectSw(0x9000, send(0x01, putAes("aes")));
    for (uint8_t left = 7; left > 0; --left) expectSw(0x63C0 | left, send(0x03, calculate("aes", kWrong)));
    TEST_ASSERT_EQUAL_HEX8(1, send(0x05).data.back());
    // A correct password gives all attempts back.
    expectSw(0x9000, send(0x03, calculate("aes", kPassword)));
    TEST_ASSERT_EQUAL_HEX8(8, send(0x05).data.back());
    for (uint8_t left = 7; left > 0; --left) expectSw(0x63C0 | left, send(0x03, calculate("aes", kWrong)));
    expectSw(0x63C0, send(0x03, calculate("aes", kWrong)));
    TEST_ASSERT_EQUAL(0, g_lastRemaining);
    expectSw(0x6A82, send(0x03, calculate("aes", kPassword)));
    expectData({}, send(0x05));
}

static void test_attempt_is_stored_before_the_comparison() {
    expectSw(0x9000, send(0x01, putAes("aes")));
    // No write: neither the right nor the wrong secret gets an answer.
    keystore_fake::g_writesLeft = 0;
    expectSw(0x6A84, send(0x03, calculate("aes", kPassword)));
    expectSw(0x6A84, send(0x03, calculate("aes", kWrong)));
    expectSw(0x6A84, send(0x02, tlv(0x7B, kFactory) + tlv(0x71, text("aes"))));
    // A cut after the first write leaves the attempt used up.
    keystore_fake::g_writesLeft = 1;
    expectSw(0x6A84, send(0x03, calculate("aes", kPassword)));
    keystore_fake::g_writesLeft = -1;
    TEST_ASSERT_EQUAL_HEX8(7, send(0x05).data.back());
    // A credential whose deletion was cut off is gone.
    for (auto& [name, record] : keystore_fake::g_records) {
        if (name.second[0] == 'c') record.pub[0] = 0;
    }
    expectSw(0x6A82, send(0x03, calculate("aes", kPassword)));
}

static void test_management_key() {
    const Data next(16, 0x11);
    expectData({8}, send(0x09));
    expectSw(0x63C7, send(0x01, putAes("aes", false, next)));
    expectData({7}, send(0x09));
    expectSw(0x9000, send(0x08, tlv(0x7B, kFactory) + tlv(0x7B, next)));
    expectData({8}, send(0x09));
    expectSw(0x63C7, send(0x01, putAes("aes")));
    expectSw(0x9000, send(0x01, putAes("aes", false, next)));
    for (uint8_t left = 7; left > 0; --left) expectSw(0x63C0 | left, send(0x02, tlv(0x7B, kWrong) + tlv(0x71, text("aes"))));
    expectSw(0x63C0, send(0x02, tlv(0x7B, kWrong) + tlv(0x71, text("aes"))));
    // Blocked for the right key too; the credentials stay usable.
    expectSw(0x63C0, send(0x02, tlv(0x7B, next) + tlv(0x71, text("aes"))));
    expectData({0}, send(0x09));
    expectSw(0x9000, send(0x03, calculate("aes", kPassword)));

    g_userConfirms = false;
    expectSw(0x6985, send(0x06, {}, 0xDE, 0xAD));
    expectData({0}, send(0x09));
    g_userConfirms = true;
    expectSw(0x6A86, send(0x06));
    expectSw(0x9000, send(0x06, {}, 0xDE, 0xAD));
    expectData({8}, send(0x09));
    expectData({}, send(0x05));
    expectSw(0x9000, send(0x01, putAes("aes")));
}

static void test_change_password() {
    const Data next(16, 'n');
    expectSw(0x9000, send(0x01, putAes("aes")));
    expectSw(0x63C7, send(0x0B, tlv(0x71, text("aes")) + tlv(0x73, kWrong) + tlv(0x73, next)));
    expectSw(0x9000, send(0x0B, tlv(0x71, text("aes")) + tlv(0x73, kPassword) + tlv(0x73, next)));
    expectSw(0x63C7, send(0x03, calculate("aes", kPassword)));
    expectSw(0x9000, send(0x03, calculate("aes", next)));
    // Nobody takes a credential over with the public factory key.
    const Data management(16, 0x11);
    expectSw(0x6985, send(0x0B, tlv(0x71, text("aes")) + tlv(0x7B, kFactory) + tlv(0x73, kPassword), 1));
    expectData({8}, send(0x09));
    expectSw(0x9000, send(0x08, tlv(0x7B, kFactory) + tlv(0x7B, management)));
    expectSw(0x63C7, send(0x0B, tlv(0x71, text("aes")) + tlv(0x7B, kWrong) + tlv(0x73, kPassword), 1));
    expectSw(0x9000, send(0x0B, tlv(0x71, text("aes")) + tlv(0x7B, management) + tlv(0x73, kPassword), 1));
    expectSw(0x9000, send(0x03, calculate("aes", kPassword)));
    // The two forms do not mix.
    expectSw(0x6A80, send(0x0B, tlv(0x71, text("aes")) + tlv(0x73, kPassword) + tlv(0x73, next), 1));
    expectSw(0x6A86, send(0x0B, tlv(0x71, text("aes")) + tlv(0x73, kPassword) + tlv(0x73, next), 2));
}

static void test_touch() {
    expectSw(0x9000, send(0x01, putAes("touch me", true)));
    expectSw(0x63C7, send(0x03, calculate("touch me", kWrong)));
    TEST_ASSERT_EQUAL(0, g_prompts.size());
    expectSw(0x9000, send(0x03, calculate("touch me", kPassword)));
    TEST_ASSERT_EQUAL_STRING("touch me", g_prompts.at(0).c_str());
    g_userConfirms = false;
    const Reply r = send(0x03, calculate("touch me", kPassword));
    expectSw(0x6982, r);
    TEST_ASSERT_EQUAL(0, r.data.size());
}

static void test_calculate_asymmetric() {
    using namespace cdc::crypto;
    expectSw(0x6A80, send(0x01, putP256("ec", Data(32, 0))));
    expectSw(0x9000, send(0x01, putP256("ec", Data(32, 0x21))));
    expectSw(0x9000, send(0x01, putP256("generated", {})));
    expectSw(0x9000, send(0x01, putAes("aes")));
    uint8_t point[65];
    TEST_ASSERT_TRUE(p256PublicKey(Data(32, 0x21).data(), point));
    expectData(Data(point, point + 65), send(0x0A, tlv(0x71, text("ec"))));
    TEST_ASSERT_EQUAL(65, send(0x0A, tlv(0x71, text("generated"))).data.size());
    expectSw(0x6983, send(0x0A, tlv(0x71, text("aes"))));

    // The HSM: a static and an ephemeral key.
    const Data hsmStatic(32, 0x31);
    const Data hsmEphemeral(32, 0x32);
    uint8_t pkSd[65];
    uint8_t epkSd[65];
    TEST_ASSERT_TRUE(p256PublicKey(hsmStatic.data(), pkSd) && p256PublicKey(hsmEphemeral.data(), epkSd));
    const Data hsmPoint(epkSd, epkSd + 65);

    const Reply epkOce = send(0x04, tlv(0x71, text("ec")) + tlv(0x73, kPassword));
    TEST_ASSERT_EQUAL(65, epkOce.data.size());
    uint8_t keys[64];
    TEST_ASSERT_TRUE(cdc::scard::scp11KeyData({hsmEphemeral.data(), epkOce.data.data()}, {hsmStatic.data(), point}, keys, 64));
    const Data both = hsmPoint + epkOce.data;
    uint8_t mac[16];
    TEST_ASSERT_TRUE(aesCmac(keys, 16, both.data(), both.size(), mac));
    const Data receipt(mac, mac + 16);
    const auto request = [&](const std::string& label, const Data& r) {
        return tlv(0x71, text(label)) + tlv(0x77, epkOce.data + hsmPoint) + tlv(0x7C, Data(pkSd, pkSd + 65)) +
               tlv(0x78, r) + tlv(0x73, kPassword);
    };
    expectSw(0x6985, send(0x03, request("generated", receipt)));
    expectData(Data(keys + 16, keys + 64), send(0x03, request("ec", receipt)));
    // The ephemeral key serves one calculation.
    expectSw(0x6985, send(0x03, request("ec", receipt)));

    // A wrong receipt yields no keys.
    const Reply again = send(0x04, tlv(0x71, text("ec")));
    Data context = again.data + hsmPoint;
    const Reply forged = send(0x03, tlv(0x71, text("ec")) + tlv(0x77, context) + tlv(0x7C, Data(pkSd, pkSd + 65)) +
                                        tlv(0x78, receipt) + tlv(0x73, kPassword));
    expectSw(0x6A80, forged);
    // Nor does a request without one.
    expectSw(0x6A80, send(0x03, tlv(0x71, text("ec")) + tlv(0x77, context) + tlv(0x7C, Data(pkSd, pkSd + 65)) +
                                    tlv(0x73, kPassword)));
    // SELECT drops the ephemeral key.
    const Reply third = send(0x04, tlv(0x71, text("ec")));
    transmit({0x00, 0xA4, 0x04, 0x00, 0x08, 0xA0, 0, 0, 5, 0x27, 0x21, 7, 1});
    expectSw(0x6985, send(0x03, tlv(0x71, text("ec")) + tlv(0x77, third.data + hsmPoint) +
                                    tlv(0x7C, Data(pkSd, pkSd + 65)) + tlv(0x78, receipt) + tlv(0x73, kPassword)));
}

static void test_malformed_commands_use_no_attempt() {
    expectSw(0x9000, send(0x01, putAes("aes")));
    const std::vector<std::pair<uint8_t, Data>> commands = {
        {0x01, putAes("new")},
        {0x02, tlv(0x7B, kFactory) + tlv(0x71, text("aes"))},
        {0x03, calculate("aes", kPassword)},
        {0x08, tlv(0x7B, kFactory) + tlv(0x7B, kWrong)},
        {0x0B, tlv(0x71, text("aes")) + tlv(0x73, kPassword) + tlv(0x73, kWrong)},
    };
    const auto before = keystore_fake::g_records.size();
    for (const auto& [ins, data] : commands) {
        for (size_t len = 0; len < data.size(); ++len) {
            expectSw(0x6A80, send(ins, Data(data.begin(), data.begin() + len)));
        }
        expectSw(0x6A80, send(ins, data + Data{0x00}));
        Data longer = data;
        longer[1] = 0x82;
        expectSw(0x6A80, send(ins, longer));
    }
    TEST_ASSERT_EQUAL(before, keystore_fake::g_records.size());
    expectData({8}, send(0x09));
    expectData(Data{0x72, 6, 38, 0} + text("aes") + Data{8}, send(0x05));
    // A chain that a different command breaks off contributes nothing to it.
    transmit({0x10, 0x02, 0, 0, 2, 0x7B, 0x10});
    expectData({8}, send(0x09));
    expectSw(0x6700, send(0x01, Data(600, 0)));
    expectSw(0x6E00, transmit({0x04, 0x05, 0, 0, 0}));
    expectSw(0x6D00, send(0x0C));
}

static void test_without_key_store() {
    keystore_fake::g_error = KeyStore::Result::UNAVAILABLE;
    // yubikit probes the retries before every command and reads 6985 as "over NFC".
    expectData({8}, send(0x09));
    expectData({}, send(0x05));
    expectSw(0x6581, send(0x01, putAes("aes")));
}

static void test_locked_badge_keeps_the_last_attempt() {
    const Data management(16, 0x11);
    expectSw(0x9000, send(0x01, putAes("aes")));
    expectSw(0x9000, send(0x08, tlv(0x7B, kFactory) + tlv(0x7B, management)));
    g_locked = true;
    for (uint8_t left = 7; left > 0; --left) {
        expectSw(0x63C0 | left, send(0x03, calculate("aes", kWrong)));
        expectSw(0x63C0 | left, send(0x02, tlv(0x7B, kWrong) + tlv(0x71, text("aes"))));
    }
    for (int i = 0; i < 3; ++i) {
        expectSw(0x6985, send(0x03, calculate("aes", kWrong)));
        expectSw(0x6985, send(0x02, tlv(0x7B, kWrong) + tlv(0x71, text("aes"))));
    }
    expectData({1}, send(0x09));
    g_locked = false;
    expectSw(0x9000, send(0x03, calculate("aes", kPassword)));
    expectSw(0x9000, send(0x02, tlv(0x7B, management) + tlv(0x71, text("aes"))));
}

static void test_lock_rule() {
    const auto refused = [](uint8_t ins, uint8_t p1 = 0) {
        apdu_t a = {};
        a.ins = ins;
        a.p1 = p1;
        return card()->refused_while_locked(&a);
    };
    for (uint8_t ins : {0x01, 0x02, 0x06, 0x08}) TEST_ASSERT_TRUE(refused(ins));
    TEST_ASSERT_TRUE(refused(0x0B, 1));
    for (uint8_t ins : {0x03, 0x04, 0x05, 0x09, 0x0A, 0x0B}) TEST_ASSERT_FALSE(refused(ins));
    expectSw(0x9000, send(0x08, tlv(0x7B, kFactory) + tlv(0x7B, Data(16, 0x11))));
    for (uint8_t ins : {0x01, 0x02, 0x08}) TEST_ASSERT_FALSE(refused(ins));
    TEST_ASSERT_FALSE(refused(0x0B, 1));
    TEST_ASSERT_TRUE(refused(0x06));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_list_and_labels);
    RUN_TEST(test_capacity_and_long_list);
    RUN_TEST(test_calculate_symmetric);
    RUN_TEST(test_password_retries);
    RUN_TEST(test_attempt_is_stored_before_the_comparison);
    RUN_TEST(test_management_key);
    RUN_TEST(test_change_password);
    RUN_TEST(test_touch);
    RUN_TEST(test_calculate_asymmetric);
    RUN_TEST(test_malformed_commands_use_no_attempt);
    RUN_TEST(test_without_key_store);
    RUN_TEST(test_locked_badge_keeps_the_last_attempt);
    RUN_TEST(test_lock_rule);
    return UNITY_END();
}
