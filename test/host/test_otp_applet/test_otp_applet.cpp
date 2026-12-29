// Host unit tests for the Yubico OTP applet (mod_2fa OtpApplet, OtpSlots)
// behind the applet dispatcher:
//   - status structure and the programming sequence as yubikit checks it
//   - the 52-byte configuration: CRC, kinds, malformed data, access code,
//     delete, update mask, swap, protection of slot 2
//   - HMAC-SHA1 challenge-response (RFC 2202) with and without padding
//   - Yubico OTP (block of yubico-c, usage and session counter over a restart
//     and a failed store), HOTP (RFC 4226 vectors), static password
//   - key sequence of a slot: tab, pause, pacing, keypad and Enter flags
//   - confirmation for a touch slot and for every change of a slot in use,
//     answered, declined, timed out; refusal while locked, NDEF, serial
// Run with: pio test -e native -f host/test_otp_applet

#include <unity.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "../../../components/cdc_scard/src/apdu.cpp"
#include "../../../components/cdc_scard/src/scard.cpp"
#include "../fakes/NoSecureChannel.h"
#define TAG OTP_TAG  // scard.cpp has its own
#include "../../../components/mod_2fa/src/OtpSlots.cpp"
#undef TAG
#include "../../../components/mod_2fa/src/OtpApplet.cpp"
#include "../../../components/cdc_views/src/TouchConfirm.cpp"
#include "../fakes/AesFake.h"
#include "../fakes/CryptoFake.h"
#include "../fakes/SecureElementStub.h"

using cdc::core::KeyStore;
using cdc::mod_2fa::OtpConfirm;
using cdc::mod_2fa::OtpKind;
using cdc::mod_2fa::OtpSlots;
using cdc::mod_2fa::OtpTicket;
using Bytes = std::vector<uint8_t>;

int64_t g_now_us = 0;
extern "C" void log_write(log_level_t, const char*, const char*, ...) {}
namespace cdc::core {
void mainWatchdogPause() {}
void mainWatchdogResume() {}
}  // namespace cdc::core

static bool g_locked = false;
extern "C" bool usb_applets_locked(void) { return g_locked; }
extern "C" uint32_t usb_applets_lock_count(void) { return 0; }
extern "C" void feedback_report(feedback_service_t service, feedback_op_t, feedback_result_t) {
    TEST_ASSERT_EQUAL(FEEDBACK_SVC_OTP, service);
}
extern "C" void feedback_report_session(feedback_service_t service, feedback_op_t, feedback_result_t) {
    TEST_ASSERT_EQUAL(FEEDBACK_SVC_OTP, service);
}
extern "C" bool scard_mgmt_serial(uint8_t out[4]) {
    memcpy(out, "\x7C\x12\x34\x56", 4);
    return true;
}

// Random bytes of the OTP block: those of the yubico-c example.
static bool g_random_ok = true;
struct FakeRandom : SecureElementStub {
    bool getRandom(uint8_t* out, uint16_t len) override {
        TEST_ASSERT_EQUAL_UINT16(2, len);
        memcpy(out, "\xC8\x9F", 2);
        return g_random_ok;
    }
};
cdc::hal::ISecureElement* cdc::hal::getSecureElementInstance() {
    static FakeRandom se;
    return &se;
}

// Key store model: records by name, with a write counter and failures.
static std::map<std::string, Bytes> g_records;
static KeyStore::Result g_get_result = KeyStore::Result::OK;
static KeyStore::Result g_put_result = KeyStore::Result::OK;
static int g_writes = 0;
KeyStore& KeyStore::instance() {
    static KeyStore store;
    return store;
}
KeyStore::State KeyStore::state() const { return State::READY; }
KeyStore::Result KeyStore::put(const char* ns, const char* name, uint8_t type, const uint8_t*, size_t,
                               const uint8_t* secret, size_t len) {
    TEST_ASSERT_EQUAL_STRING("otp", ns);
    if (g_put_result != Result::OK) return g_put_result;
    g_writes++;
    g_records[name].assign(1, type);
    g_records[name].insert(g_records[name].end(), secret, secret + len);
    return Result::OK;
}
KeyStore::Result KeyStore::get(const char*, const char* name, uint8_t* type, uint8_t*, size_t* pubLen, uint8_t* secret,
                               size_t* len) {
    if (g_get_result != Result::OK) return g_get_result;
    const auto it = g_records.find(name);
    if (it == g_records.end()) return Result::NOT_FOUND;
    if (it->second.size() - 1 > *len) return Result::BUFFER_TOO_SMALL;
    *type = it->second[0];
    *pubLen = 0;
    *len = it->second.size() - 1;
    memcpy(secret, it->second.data() + 1, *len);
    return Result::OK;
}
KeyStore::Result KeyStore::eraseNamespace(const char*) {
    g_records.clear();
    return Result::OK;
}

// Touch prompt.
static bool g_user_confirms = true;
struct Prompt {
    OtpConfirm what;
    int slot;
};
static std::vector<Prompt> g_prompts;
static bool confirm(OtpConfirm what, uint8_t slot) {
    g_prompts.push_back({what, slot});
    return g_user_confirms;
}

static constexpr uint8_t kWrite1 = 0x01, kWrite2 = 0x03, kUpdate1 = 0x04, kUpdate2 = 0x05, kSwap = 0x06;
static constexpr uint8_t kHmac1 = 0x30, kHmac2 = 0x38;
static const Bytes kNoCode(6, 0);
static const Bytes kCode = {1, 2, 3, 4, 5, 6};

static Bytes bytes(const std::string& text) { return Bytes(text.begin(), text.end()); }

static Bytes unhex(const char* text) {
    Bytes out;
    for (; *text; text += 2) out.push_back((uint8_t)std::stoi(std::string(text, 2), nullptr, 16));
    return out;
}

struct Config {
    Bytes fixed;
    Bytes uid = Bytes(6, 0);
    Bytes key = Bytes(16, 0);
    uint8_t ext = 0x24;  // yubikit default: serial by API, update allowed
    uint8_t tkt = 0;
    uint8_t cfg = 0;
    Bytes code = kNoCode;

    // yubikit _build_config().
    Bytes build() const {
        Bytes c = fixed;
        c.resize(16);
        c.insert(c.end(), uid.begin(), uid.end());
        c.insert(c.end(), key.begin(), key.end());
        c.insert(c.end(), code.begin(), code.end());
        c.insert(c.end(), {(uint8_t)fixed.size(), ext, tkt, cfg, 0, 0});
        return withCrc(c);
    }
    static Bytes withCrc(Bytes c) {
        c.resize(50);
        const uint16_t crc = (uint16_t)~cdc::core::crc16(c.data(), c.size());
        c.push_back((uint8_t)crc);
        c.push_back((uint8_t)(crc >> 8));
        return c;
    }
};

static Config hmacConfig(const Bytes& key, uint8_t extraCfg = 0x04) {
    Config c;
    c.key.assign(key.begin(), key.begin() + 16);
    c.uid.assign(key.begin() + 16, key.end());
    c.uid.resize(6);
    c.tkt = 0x40;
    c.cfg = 0x22 | extraCfg;
    return c;
}

// yubico-c ykparse example: key, private ID, public ID dteffuje.
static Config yubicoConfig() {
    Config c;
    c.fixed = unhex("2d344e83");
    c.uid = unhex("8792ebfe26cc");
    c.key = unhex("ecde18dbe76fbd0c33330f1c354871db");
    c.ext |= 0x10;
    c.tkt = 0x20;
    return c;
}

static Config hotpConfig() {
    Config c = hmacConfig(bytes("12345678901234567890"), 0);
    c.cfg = 0x40;
    c.tkt = 0x60;
    return c;
}

static Bytes transmit(const Bytes& cmd) {
    uint8_t resp[300];
    const int n = scard_dispatch_apdu(cmd.data(), cmd.size(), resp, sizeof(resp));
    TEST_ASSERT_GREATER_OR_EQUAL(2, n);
    return Bytes(resp, resp + n);
}
static uint16_t swOf(const Bytes& r) { return (uint16_t)(r[r.size() - 2] << 8 | r[r.size() - 1]); }
static Bytes dataOf(Bytes r) {
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(r));
    r.resize(r.size() - 2);
    return r;
}
static Bytes command(uint8_t p1, const Bytes& data) {
    Bytes cmd = {0x00, 0x01, p1, 0x00};
    if (!data.empty()) cmd.push_back((uint8_t)data.size());
    cmd.insert(cmd.end(), data.begin(), data.end());
    return transmit(cmd);
}
static Bytes select() {
    return dataOf(transmit({0x00, 0xA4, 0x04, 0x00, 0x07, 0xA0, 0x00, 0x00, 0x05, 0x27, 0x20, 0x01}));
}
static Bytes program(uint8_t p1, const Bytes& config, const Bytes& code = kNoCode) {
    Bytes data = config;
    data.insert(data.end(), code.begin(), code.end());
    return command(p1, data);
}
static void expectBytes(const Bytes& expected, const Bytes& actual) {
    TEST_ASSERT_EQUAL_size_t(expected.size(), actual.size());
    TEST_ASSERT_EQUAL_HEX8_ARRAY(expected.data(), actual.data(), expected.size());
}

/// The keys as text: raw usages as <xx> or <Sxx>, a pause as _.
static std::string typed(const OtpTicket& t) {
    std::string out;
    for (size_t i = 0; i < t.count; i++) {
        const auto& key = t.keys[i];
        char raw[8] = "_";
        if (key.usage) snprintf(raw, sizeof(raw), "<%s%02x>", key.shift ? "S" : "", key.usage);
        out += key.character ? std::string(1, key.character) : std::string(raw);
    }
    return out;
}
static std::string typeSlot(OtpSlots& slots, uint8_t slot) {
    OtpTicket t;
    TEST_ASSERT_EQUAL(OtpSlots::Result::OK, slots.ticket(slot, t));
    return typed(t);
}

/// Decrypts nothing: checks a modhex OTP by encrypting the expected block.
static std::string otpText(uint16_t usage, uint8_t session, uint32_t ticks) {
    uint8_t block[16] = {0x87, 0x92, 0xeb, 0xfe, 0x26, 0xcc, (uint8_t)usage, (uint8_t)(usage >> 8),
                         (uint8_t)ticks, (uint8_t)(ticks >> 8), (uint8_t)(ticks >> 16), session, 0xc8, 0x9f};
    const uint16_t crc = (uint16_t)~cdc::core::crc16(block, 14);
    block[14] = (uint8_t)crc;
    block[15] = (uint8_t)(crc >> 8);
    uint8_t out[16];
    TEST_ASSERT_TRUE(cdc::crypto::aesEncryptBlock(yubicoConfig().key.data(), 16, block, out));
    std::string text;
    for (uint8_t b : out) {
        text += "cbdefghijklnrtuv"[b >> 4];
        text += "cbdefghijklnrtuv"[b & 15];
    }
    return text;
}

/// \p count prompts since setUp(), the last one for \p what and \p slot.
static void expectPrompts(size_t count, OtpConfirm what, int slot) {
    TEST_ASSERT_EQUAL_size_t(count, g_prompts.size());
    TEST_ASSERT_EQUAL(what, g_prompts.back().what);
    TEST_ASSERT_EQUAL_INT(slot, g_prompts.back().slot);
}

void setUp(void) {
    g_locked = false;
    g_random_ok = true;
    g_get_result = g_put_result = KeyStore::Result::OK;
    g_user_confirms = true;
    g_prompts.clear();
    g_now_us = 0;
    TEST_ASSERT_TRUE(OtpSlots::instance().reset());
    g_writes = 0;
    TEST_ASSERT_TRUE(scard_register_applet(cdc::mod_2fa::otp_applet(confirm), false));
    select();
}
void tearDown(void) { scard_unregister_applet("otp"); }

static void test_aes_fake_fips197(void) {
    const Bytes key = unhex("000102030405060708090a0b0c0d0e0f");
    const Bytes plain = unhex("00112233445566778899aabbccddeeff");
    uint8_t out[16];
    TEST_ASSERT_TRUE(cdc::crypto::aesEncryptBlock(key.data(), key.size(), plain.data(), out));
    expectBytes(unhex("69c4e0d86a7b0430d8cdb78070b4c55a"), Bytes(out, out + 16));
}

static void test_status_and_sequence(void) {
    expectBytes({5, 7, 4, 0, 0, 0}, select());
    const Bytes touch = hmacConfig(Bytes(20, 7), 0x0C).build();
    const Bytes plain = hmacConfig(Bytes(20, 7)).build();
    // Slot 2 without touch, then slot 1 that types, then slot 2 with touch.
    expectBytes({5, 7, 4, 1, 0x02, 0}, dataOf(program(kWrite2, plain)));
    expectBytes({5, 7, 4, 2, 0x07, 0}, dataOf(program(kWrite1, yubicoConfig().build())));
    expectBytes({5, 7, 4, 3, 0x0F, 0}, dataOf(program(kWrite2, touch)));
    expectBytes({5, 7, 4, 3, 0x0F, 0}, dataOf(transmit({0x00, 0x03, 0x00, 0x00, 0x00})));
    expectBytes({5, 7, 4, 1, 0x0F, 0}, select());
    // The last slot that goes empties the sequence.
    expectBytes({5, 7, 4, 2, 0x0A, 0}, dataOf(program(kWrite1, Bytes(52, 0))));
    expectBytes({5, 7, 4, 0, 0, 0}, dataOf(program(kWrite2, Bytes(52, 0))));
    // Deleting an empty slot: ykman delete -f accepts only a step by one.
    expectBytes({5, 7, 4, 1, 0, 0}, dataOf(program(kWrite1, Bytes(52, 0))));

    Config led = yubicoConfig();
    led.ext |= 0x80;
    TEST_ASSERT_EQUAL_HEX8(0x15, dataOf(program(kWrite1, led.build()))[4]);
}

static void test_malformed_configurations(void) {
    const Bytes good = yubicoConfig().build();
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite1, good)));
    const Bytes before = g_records["slots"];

    for (size_t i = 0; i < good.size(); i++) {  // every byte is covered by the CRC
        Bytes bad = good;
        bad[i] ^= 0x01;
        TEST_ASSERT_EQUAL_HEX16(0x6A80, swOf(program(kWrite1, bad)));
        TEST_ASSERT_EQUAL_HEX16(0x6A80, swOf(program(kUpdate1, bad)));
    }
    Bytes longFixed = good;
    longFixed[44] = 17;
    TEST_ASSERT_EQUAL_HEX16(0x6A80, swOf(program(kWrite1, Config::withCrc(longFixed))));
    Bytes rfu = good;
    rfu[49] = 1;
    TEST_ASSERT_EQUAL_HEX16(0x6A80, swOf(program(kWrite1, Config::withCrc(rfu))));
    Config staticTicket = yubicoConfig();
    staticTicket.cfg = 0x20;
    TEST_ASSERT_EQUAL_HEX16(0x6A80, swOf(program(kWrite1, staticTicket.build())));
    TEST_ASSERT_EQUAL_HEX16(0x6A80, swOf(program(kUpdate1, Bytes(52, 0))));

    TEST_ASSERT_EQUAL_HEX16(0x6700, swOf(command(kWrite1, good)));  // no access code field
    TEST_ASSERT_EQUAL_HEX16(0x6700, swOf(command(kWrite1, Bytes(59, 0))));
    TEST_ASSERT_EQUAL_HEX16(0x6700, swOf(command(kWrite1, {})));
    TEST_ASSERT_EQUAL_HEX16(0x6700, swOf(command(kSwap, {})));
    TEST_ASSERT_EQUAL_HEX16(0x6700, swOf(command(kHmac1, {})));
    TEST_ASSERT_EQUAL_HEX16(0x6700, swOf(command(kHmac1, Bytes(65, 1))));
    TEST_ASSERT_EQUAL_HEX16(0x6700, swOf(command(0x20, Bytes(5, 1))));
    TEST_ASSERT_EQUAL_HEX16(0x6A86, swOf(command(0x12, Bytes(51, 1))));
    TEST_ASSERT_EQUAL_HEX16(0x6A86, swOf(transmit({0x00, 0x01, 0x10, 0x01})));
    TEST_ASSERT_EQUAL_HEX16(0x6D00, swOf(transmit({0x00, 0x02, 0x00, 0x00})));
    TEST_ASSERT_EQUAL_HEX16(0x6E00, swOf(transmit({0x80, 0x01, 0x10, 0x00})));
    TEST_ASSERT_TRUE(before == g_records["slots"]);
    TEST_ASSERT_EQUAL_UINT8(1, dataOf(transmit({0x00, 0x03, 0x00, 0x00}))[3]);
}

static void test_ndef_and_serial(void) {
    TEST_ASSERT_EQUAL_HEX16(0x6985, swOf(command(0x08, Bytes(62, 0))));
    TEST_ASSERT_EQUAL_HEX16(0x6985, swOf(command(0x09, Bytes(62, 0))));
    expectBytes({0x7C, 0x12, 0x34, 0x56}, dataOf(command(0x10, {})));
}

static void test_access_code(void) {
    Config c = hmacConfig(Bytes(20, 9));
    c.code = kCode;
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite2, c.build())));
    const Bytes zero(52, 0);
    for (size_t i = 0; i < kCode.size(); i++) {
        Bytes wrong = kCode;
        wrong[i] ^= 0x80;
        TEST_ASSERT_EQUAL_HEX16(0x6982, swOf(program(kWrite2, zero, wrong)));
    }
    TEST_ASSERT_EQUAL_HEX16(0x6982, swOf(program(kWrite2, c.build())));
    TEST_ASSERT_EQUAL_HEX16(0x6982, swOf(program(kUpdate2, Config().build())));
    TEST_ASSERT_EQUAL_HEX16(0x6982, swOf(command(kSwap, kNoCode)));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(command(kHmac2, Bytes(64, 1))));  // guards changes only
    // The access code of an update replaces the stored one; zeros remove it.
    Config update;
    update.code = kNoCode;
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kUpdate2, update.build(), kCode)));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(command(kSwap, kNoCode)));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite1, zero)));
}

static void test_slot1_protects_slot2(void) {
    Config first = yubicoConfig();
    first.tkt |= 0x80;
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite2, first.build())));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite1, first.build())));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite2, Bytes(52, 0))));  // slot 2 has the flag too
    TEST_ASSERT_EQUAL_HEX16(0x6982, swOf(program(kWrite2, yubicoConfig().build())));
    TEST_ASSERT_EQUAL_HEX16(0x6982, swOf(command(kSwap, kNoCode)));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite1, yubicoConfig().build())));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite2, yubicoConfig().build())));
}

static void test_update_changes_only_flags(void) {
    TEST_ASSERT_EQUAL_HEX16(0x6A82, swOf(program(kUpdate1, Config().build())));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite1, hotpConfig().build())));
    TEST_ASSERT_EQUAL_STRING("755224\n", typeSlot(OtpSlots::instance(), 0).c_str());

    Config update;
    update.key = Bytes(16, 0xFF);
    update.uid = Bytes(6, 0xFF);
    update.tkt = 0xC4;  // tab at the end; the kind bit and protection are not taken over
    update.cfg = 0xFF;
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kUpdate1, update.build())));
    OtpTicket t;
    TEST_ASSERT_EQUAL(OtpSlots::Result::OK, OtpSlots::instance().ticket(0, t));
    TEST_ASSERT_EQUAL_STRING("287082\t", typed(t).c_str());  // same key, next counter
    TEST_ASSERT_EQUAL_UINT16(30, t.pacingMs);

    // Without the update flag the slot can only be written anew.
    update.ext = 0;
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kUpdate1, update.build())));
    TEST_ASSERT_EQUAL_HEX16(0x6985, swOf(program(kUpdate1, update.build())));
}

static void test_update_keeps_touch_of_a_challenge_slot(void) {
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite2, hmacConfig(Bytes(20, 3), 0x0C).build())));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kUpdate2, Config().build())));
    TEST_ASSERT_EQUAL_HEX8(0x0A, select()[4]);
    // A dormant slot stays valid and answers nothing until an update wakes it.
    Config dormant;
    dormant.ext |= 0x40;
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kUpdate2, dormant.build())));
    TEST_ASSERT_EQUAL_HEX16(0x6985, swOf(command(kHmac2, Bytes(64, 1))));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kUpdate2, Config().build())));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(command(kHmac2, Bytes(64, 1))));
}

static Bytes padded(Bytes challenge, uint8_t with) {
    challenge.resize(64, with);
    return challenge;
}

static void test_hmac_vectors(void) {
    // RFC 2202, test cases 1 and 2 (key padded with zeros to 20 bytes).
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite1, hmacConfig(Bytes(20, 0x0B)).build())));
    Bytes jefe = bytes("Jefe");
    jefe.resize(20);
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite2, hmacConfig(jefe).build())));
    const Bytes hiThere = unhex("b617318655057264e28bc0b6fb378c8ef146be00");
    expectBytes(hiThere, dataOf(command(kHmac1, padded(bytes("Hi There"), 0))));
    expectBytes(unhex("effcdf6ae5eb2fa2d27416d5f184df9c259a7c79"),
                dataOf(command(kHmac2, padded(bytes("what do ya want for nothing?"), 1))));
    // Without HMAC_LT64 the padding is part of the message.
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite1, hmacConfig(Bytes(20, 0x0B), 0).build())));
    const Bytes whole = dataOf(command(kHmac1, padded(bytes("Hi There"), 0)));
    TEST_ASSERT_FALSE(hiThere == whole);
    uint8_t expected[20];
    const Bytes message = padded(bytes("Hi There"), 0);
    TEST_ASSERT_TRUE(cdc::crypto::hmac(cdc::crypto::Hash::Sha1, Bytes(20, 0x0B).data(), 20, message.data(), 64, expected));
    expectBytes(Bytes(expected, expected + 20), whole);
    // An empty slot and one of another kind are told apart from a declined touch.
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite1, yubicoConfig().build())));
    TEST_ASSERT_EQUAL_HEX16(0x6A82, swOf(command(kHmac1, message)));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite1, Bytes(52, 0))));
    TEST_ASSERT_EQUAL_HEX16(0x6A82, swOf(command(kHmac1, message)));
    TEST_ASSERT_EQUAL_HEX16(0x6A82, swOf(command(0x28, Bytes(6, 0))));
}

static void test_touch(void) {
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite2, hmacConfig(Bytes(20, 3), 0x0C).build())));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(command(kHmac2, Bytes(64, 1))));
    expectPrompts(1, OtpConfirm::CHALLENGE, 1);
    g_user_confirms = false;
    const Bytes refused = command(kHmac2, Bytes(64, 1));
    TEST_ASSERT_EQUAL_HEX16(0x6985, swOf(refused));
    TEST_ASSERT_EQUAL_size_t(2, refused.size());
    // Other transports learn with the answer that it has to wait for a confirmation.
    uint8_t out[20];
    bool touch = false;
    TEST_ASSERT_EQUAL(OtpSlots::Result::OK, OtpSlots::instance().hmac(1, Bytes(64, 1).data(), out, &touch));
    TEST_ASSERT_TRUE(touch);
}

static void test_changes_need_confirmation(void) {
    const Bytes first = hmacConfig(Bytes(20, 3)).build();
    const Bytes second = hmacConfig(Bytes(20, 4)).build();
    const Bytes zero(52, 0);
    // Empty slots ask nothing.
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(command(kSwap, kNoCode)));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite1, zero)));
    TEST_ASSERT_EQUAL_HEX16(0x6A82, swOf(program(kUpdate2, Config().build())));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite2, first)));
    // Nor does a change that is refused anyway.
    TEST_ASSERT_EQUAL_HEX16(0x6A80, swOf(program(kWrite2, Bytes(52, 1))));
    TEST_ASSERT_EQUAL_size_t(0, g_prompts.size());

    select();
    const Bytes before = g_records["slots"];
    g_user_confirms = false;
    TEST_ASSERT_EQUAL_HEX16(0x6985, swOf(program(kWrite2, second)));
    expectPrompts(1, OtpConfirm::OVERWRITE, 1);
    TEST_ASSERT_EQUAL_HEX16(0x6985, swOf(program(kWrite2, zero)));
    expectPrompts(2, OtpConfirm::ERASE, 1);
    TEST_ASSERT_EQUAL_HEX16(0x6985, swOf(program(kUpdate2, Config().build())));
    expectPrompts(3, OtpConfirm::UPDATE, 1);
    TEST_ASSERT_EQUAL_HEX16(0x6985, swOf(command(kSwap, kNoCode)));
    TEST_ASSERT_EQUAL_size_t(4, g_prompts.size());
    TEST_ASSERT_EQUAL(OtpConfirm::SWAP, g_prompts.back().what);
    // Nothing changed, and the sequence does not report a write.
    TEST_ASSERT_TRUE(before == g_records["slots"]);
    expectBytes({5, 7, 4, 1, 0x02, 0}, dataOf(transmit({0x00, 0x03, 0x00, 0x00})));
    // The other slot is empty.
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite1, first)));
    TEST_ASSERT_EQUAL_size_t(4, g_prompts.size());

    g_user_confirms = true;
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite2, second)));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(command(kSwap, kNoCode)));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kUpdate1, Config().build())));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite1, zero)));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite2, zero)));
    expectPrompts(9, OtpConfirm::ERASE, 1);

    // A wrong access code is refused without a prompt.
    Config guarded = hmacConfig(Bytes(20, 9));
    guarded.code = kCode;
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite1, guarded.build())));
    TEST_ASSERT_EQUAL_HEX16(0x6982, swOf(program(kWrite1, zero)));
    TEST_ASSERT_EQUAL_HEX16(0x6982, swOf(command(kSwap, kNoCode)));
    TEST_ASSERT_EQUAL_size_t(9, g_prompts.size());
}

// The prompt of the badge (cdc_views TouchConfirm) with a clock of the test.
static std::atomic<int64_t> g_prompt_now{0};
static cdc::ui::TouchConfirm g_touch([]() -> int64_t { return g_prompt_now; }, [] { return false; });
static bool waitForPrompt(cdc::ui::TouchConfirm::Request* request) {
    for (int i = 0; i < 500; i++) {
        if (g_touch.takeRequest(request)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}
/// Status word of a delete of \p p1's slot, for a thread of its own.
static uint16_t eraseSlot(uint8_t p1) {
    uint8_t cmd[5 + 58] = {0x00, 0x01, p1, 0x00, 58};
    uint8_t resp[16];
    const int n = scard_dispatch_apdu(cmd, sizeof(cmd), resp, sizeof(resp));
    return n < 2 ? 0 : (uint16_t)(resp[n - 2] << 8 | resp[n - 1]);
}

static void test_one_prompt_at_a_time_and_timeout(void) {
    scard_unregister_applet("otp");
    scard_register_applet(cdc::mod_2fa::otp_applet([](OtpConfirm what, uint8_t slot) {
        return g_touch.confirm((uint8_t)what, slot, false);
    }), false);
    select();
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite1, hmacConfig(Bytes(20, 3)).build())));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite2, hmacConfig(Bytes(20, 4)).build())));

    uint16_t firstSw = 0, secondSw = 0;
    cdc::ui::TouchConfirm::Request a = {}, b = {};
    std::thread first([&] { firstSw = eraseSlot(kWrite1); });
    const bool firstAsked = waitForPrompt(&a);
    std::thread second([&] { secondSw = eraseSlot(kWrite2); });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    // The second request waits and leaves the open prompt alone.
    const bool onlyFirst = g_touch.isWaiting(a.id) && !g_touch.takeRequest(&b);
    g_touch.answer(a.id, true);
    first.join();
    const bool secondAsked = waitForPrompt(&b);
    // An answer to the first prompt does not count for the second one.
    g_touch.answer(a.id, true);
    g_prompt_now += cdc::ui::TouchConfirm::kTimeoutMs;
    second.join();

    TEST_ASSERT_TRUE(firstAsked);
    TEST_ASSERT_TRUE(onlyFirst);
    TEST_ASSERT_TRUE(secondAsked);
    TEST_ASSERT_EQUAL_UINT8(0, a.keyRef);
    TEST_ASSERT_EQUAL_UINT8(1, b.keyRef);
    TEST_ASSERT_EQUAL_HEX16(0x9000, firstSw);
    TEST_ASSERT_EQUAL_HEX16(0x6985, secondSw);
    TEST_ASSERT_EQUAL(OtpKind::EMPTY, OtpSlots::instance().kind(0));
    TEST_ASSERT_EQUAL(OtpKind::HMAC_CHALLENGE, OtpSlots::instance().kind(1));
}

static void test_locked_badge(void) {
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite1, hmacConfig(Bytes(20, 3)).build())));
    g_locked = true;
    select();
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(transmit({0x00, 0x03, 0x00, 0x00})));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(command(0x10, {})));
    TEST_ASSERT_EQUAL_HEX16(0x6985, swOf(command(kHmac1, Bytes(64, 1))));
    TEST_ASSERT_EQUAL_HEX16(0x6985, swOf(command(0x20, Bytes(6, 1))));
    TEST_ASSERT_EQUAL_HEX16(0x6985, swOf(program(kWrite1, Bytes(52, 0))));
    TEST_ASSERT_EQUAL_HEX16(0x6985, swOf(program(kUpdate1, Config().build())));
    TEST_ASSERT_EQUAL_HEX16(0x6985, swOf(command(kSwap, kNoCode)));
    TEST_ASSERT_EQUAL_size_t(0, g_prompts.size());
}

static void test_yubico_otp_block(void) {
    // The OTP of the yubico-c example without its CRC and random fields taken over.
    TEST_ASSERT_EQUAL_STRING("hknhfjbrjnlnldnhcujvddbikngjrtgh", otpText(0x13, 0x11, 0xC230).c_str());

    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite1, yubicoConfig().build())));
    OtpSlots& slots = OtpSlots::instance();
    g_now_us = 125000LL * 0x01C230;
    TEST_ASSERT_EQUAL_STRING(("dteffuje" + otpText(1, 0, 0x01C230) + "\n").c_str(), typeSlot(slots, 0).c_str());
    const int writes = g_writes;
    TEST_ASSERT_EQUAL_STRING(("dteffuje" + otpText(1, 1, 0x01C230) + "\n").c_str(), typeSlot(slots, 0).c_str());
    TEST_ASSERT_EQUAL_INT(writes, g_writes);  // the session counter costs no write

    // A restart continues with the next usage counter; the counter follows a swap.
    OtpSlots restarted;
    TEST_ASSERT_EQUAL(OtpSlots::Result::OK, restarted.swap(kNoCode.data(), true));
    TEST_ASSERT_EQUAL_STRING(("dteffuje" + otpText(2, 0, 0x01C230) + "\n").c_str(), typeSlot(restarted, 1).c_str());

    // 256 OTPs in one session carry over into the usage counter.
    for (int i = 1; i < 256; i++) typeSlot(restarted, 1);
    TEST_ASSERT_EQUAL_STRING(("dteffuje" + otpText(3, 0, 0x01C230) + "\n").c_str(), typeSlot(restarted, 1).c_str());
}

static void test_no_value_without_a_stored_counter(void) {
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite1, yubicoConfig().build())));
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite2, hotpConfig().build())));
    OtpSlots& slots = OtpSlots::instance();
    OtpTicket t;
    g_put_result = KeyStore::Result::FAILED;
    TEST_ASSERT_EQUAL(OtpSlots::Result::FAILED, slots.ticket(0, t));
    TEST_ASSERT_EQUAL_size_t(0, t.count);
    TEST_ASSERT_EQUAL(OtpSlots::Result::FAILED, slots.ticket(1, t));
    TEST_ASSERT_EQUAL_size_t(0, t.count);
    g_put_result = KeyStore::Result::OK;
    g_random_ok = false;
    TEST_ASSERT_EQUAL(OtpSlots::Result::FAILED, slots.ticket(0, t));
    g_random_ok = true;
    TEST_ASSERT_EQUAL_STRING(("dteffuje" + otpText(1, 0, 0) + "\n").c_str(), typeSlot(slots, 0).c_str());

    // At its end the usage counter stops the slot (yubico-c: 15 bits).
    Bytes& record = g_records["slots"];
    record[1 + 52] = 0xFF;
    record[1 + 53] = 0x7F;
    OtpSlots restarted;
    TEST_ASSERT_EQUAL(OtpSlots::Result::NOT_ALLOWED, restarted.ticket(0, t));
}

static void test_otp_challenge(void) {
    Config c = yubicoConfig();
    c.tkt = 0x40;
    c.cfg = 0x20;
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite2, c.build())));
    TEST_ASSERT_EQUAL_HEX8(0x02, select()[4]);
    std::string text;
    for (uint8_t b : dataOf(command(0x28, Bytes(6, 0)))) {
        text += "cbdefghijklnrtuv"[b >> 4];
        text += "cbdefghijklnrtuv"[b & 15];
    }
    TEST_ASSERT_EQUAL_STRING(otpText(1, 0, 0).c_str(), text.c_str());
    // A challenge equal to the private ID leaves zeros in its place.
    uint8_t block[16] = {0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0xc8, 0x9f};
    const uint16_t crc = (uint16_t)~cdc::core::crc16(block, 14);
    block[14] = (uint8_t)crc;
    block[15] = (uint8_t)(crc >> 8);
    uint8_t expected[16];
    TEST_ASSERT_TRUE(cdc::crypto::aesEncryptBlock(c.key.data(), 16, block, expected));
    expectBytes(Bytes(expected, expected + 16), dataOf(command(0x28, c.uid)));
    TEST_ASSERT_EQUAL_HEX16(0x6A82, swOf(command(kHmac2, Bytes(64, 0))));
    OtpTicket t;
    TEST_ASSERT_EQUAL(OtpSlots::Result::NOT_CONFIGURED, OtpSlots::instance().ticket(1, t));
}

static void test_hotp(void) {
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite1, hotpConfig().build())));
    // RFC 4226 appendix D, over a restart after every code.
    for (const char* code : {"755224\n", "287082\n", "359152\n", "969429\n", "338314\n"}) {
        OtpSlots restarted;
        TEST_ASSERT_EQUAL_STRING(code, typeSlot(restarted, 0).c_str());
    }

    // Moving factor 16 * 5, 8 digits; token id: two bytes modhex, the rest hex.
    Config c = hotpConfig();
    c.uid[5] = 5;
    c.cfg = 0x42;
    c.fixed = unhex("e1631234");
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite1, c.build())));
    const std::string first = typeSlot(OtpSlots::instance(), 0);
    TEST_ASSERT_EQUAL_STRING("ubhe1234", first.substr(0, 8).c_str());
    TEST_ASSERT_EQUAL_size_t(17, first.size());
    const uint8_t factor[8] = {0, 0, 0, 0, 0, 0, 0, 80};
    uint8_t mac[20];
    TEST_ASSERT_TRUE(cdc::crypto::hmac(cdc::crypto::Hash::Sha1, bytes("12345678901234567890").data(), 20, factor, 8, mac));
    const uint8_t* p = mac + (mac[19] & 15);
    char expected[16];
    snprintf(expected, sizeof(expected), "%08u\n",
             (unsigned)(((p[0] & 0x7Fu) << 24 | p[1] << 16 | p[2] << 8 | p[3]) % 100000000u));
    TEST_ASSERT_EQUAL_STRING(expected, first.substr(8).c_str());

    // Digits from the numeric keypad.
    c = hotpConfig();
    c.ext |= 0x08;
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite1, c.build())));
    TEST_ASSERT_EQUAL_STRING("<5f><5d><5d><5a><5a><5c>\n", typeSlot(OtpSlots::instance(), 0).c_str());
}

static void test_static_password(void) {
    // "Ab1" as ykman encodes it for the US layout, padded to 38 scan codes.
    Config c;
    c.fixed = {0x84, 0x05, 0x1E};
    c.fixed.resize(16);
    c.cfg = 0x02 | 0x04;
    c.tkt = 0x20;
    c.key[15] = 0xB8;
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite1, c.build())));
    OtpTicket t;
    TEST_ASSERT_EQUAL(OtpSlots::Result::OK, OtpSlots::instance().ticket(0, t));
    TEST_ASSERT_EQUAL_STRING("<S04><05><1e><S38>\n", typed(t).c_str());
    TEST_ASSERT_EQUAL_UINT16(10, t.pacingMs);
    TEST_ASSERT_EQUAL_INT(1, g_writes);  // typing stores nothing
}

static void test_ticket_flags_and_longest_ticket(void) {
    Config c = yubicoConfig();
    c.fixed.resize(16);
    c.tkt = 0x3F;
    c.cfg = 0x01;
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite1, c.build())));
    OtpTicket t;
    TEST_ASSERT_EQUAL(OtpSlots::Result::OK, OtpSlots::instance().ticket(0, t));
    TEST_ASSERT_EQUAL_size_t(OtpTicket::MAX_KEYS, t.count);
    TEST_ASSERT_EQUAL_STRING(("\tcbdefghijklnrtuvdteffuje" + std::string(24, 'c') + "\t_" + otpText(1, 0, 0) + "\t_\n").c_str(),
                             typed(t).c_str());
}

static void test_store_states(void) {
    const Bytes config = yubicoConfig().build();
    // No badge PIN: the applet answers, every change is refused.
    g_get_result = g_put_result = KeyStore::Result::UNAVAILABLE;
    expectBytes({5, 7, 4, 0, 0, 0}, select());
    TEST_ASSERT_EQUAL_HEX16(0x6985, swOf(program(kWrite1, config)));
    // A storage error is no empty slot.
    g_get_result = KeyStore::Result::FAILED;
    TEST_ASSERT_EQUAL_HEX16(0x6581, swOf(program(kWrite1, config)));
    g_get_result = KeyStore::Result::OK;
    g_put_result = KeyStore::Result::FULL;
    TEST_ASSERT_EQUAL_HEX16(0x6A84, swOf(program(kWrite1, config)));
    TEST_ASSERT_EQUAL_HEX8(0, dataOf(transmit({0x00, 0x03, 0x00, 0x00}))[4]);
    // A record that does not open gives way to the next write, after a question.
    g_get_result = KeyStore::Result::DAMAGED;
    g_put_result = KeyStore::Result::OK;
    g_prompts.clear();
    g_user_confirms = false;
    TEST_ASSERT_EQUAL_HEX16(0x6985, swOf(program(kWrite1, config)));
    g_user_confirms = true;
    TEST_ASSERT_EQUAL_HEX16(0x9000, swOf(program(kWrite1, config)));
    TEST_ASSERT_EQUAL_size_t(2, g_prompts.size());
    g_get_result = KeyStore::Result::OK;
    TEST_ASSERT_TRUE(OtpSlots::instance().reset());
    TEST_ASSERT_EQUAL(OtpKind::EMPTY, OtpSlots::instance().kind(0));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_aes_fake_fips197);
    RUN_TEST(test_status_and_sequence);
    RUN_TEST(test_malformed_configurations);
    RUN_TEST(test_ndef_and_serial);
    RUN_TEST(test_access_code);
    RUN_TEST(test_slot1_protects_slot2);
    RUN_TEST(test_update_changes_only_flags);
    RUN_TEST(test_update_keeps_touch_of_a_challenge_slot);
    RUN_TEST(test_hmac_vectors);
    RUN_TEST(test_touch);
    RUN_TEST(test_changes_need_confirmation);
    RUN_TEST(test_one_prompt_at_a_time_and_timeout);
    RUN_TEST(test_locked_badge);
    RUN_TEST(test_yubico_otp_block);
    RUN_TEST(test_no_value_without_a_stored_counter);
    RUN_TEST(test_otp_challenge);
    RUN_TEST(test_hotp);
    RUN_TEST(test_static_password);
    RUN_TEST(test_ticket_flags_and_longest_ticket);
    RUN_TEST(test_store_states);
    return UNITY_END();
}
