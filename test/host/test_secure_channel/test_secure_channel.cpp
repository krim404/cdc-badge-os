// Host unit tests for the rules of the secure channel in the applet
// dispatcher (cdc_scard/scard.cpp, scp.cpp, sd.cpp), with a model of the
// ciphers. The protocol itself is checked with real crypto against pyca and
// yubikit by tools/tests/test_secure_channel.py.
//   - an applet gets the same command and keeps its response, status word and
//     INS for the rest of a response, with and without a channel
//   - what an applet granted in a channel ends with it: wrong MAC, SELECT of
//     any name, card reset, lock, filter, unregistered applet
//   - no unprotected command reaches an applet while a channel is open, and
//     none from before it (a verified PIN, an open command chain) into it
//   - the badge lock refuses the same commands inside of a channel
//   - the Security Domain: one confirmation per channel, a reset only with a
//     confirmation, factory keys after a power cut, a full or failing store
// Run with: pio test -e native

#include <unity.h>

#include <string>
#include <vector>

#include "../../../components/cdc_scard/src/apdu.cpp"
#include "../../../components/cdc_scard/src/scard.cpp"
#include "../../../components/cdc_scard/src/scp_keys.h"
#include "../fakes/KeyStoreFake.h"
#include "../fakes/RandomElement.h"
#include "../fakes/ScpCryptoModel.h"
#include "cdc_scard/resp_chain.h"
#include "cdc_scard/scp_crypto.h"

namespace scp = cdc::scard::scp;
namespace keys = cdc::scard::keys;
using Data = std::vector<uint8_t>;

extern "C" void log_write(log_level_t, const char*, const char*, ...) {}
namespace cdc::core {
void mainWatchdogPause() {}
void mainWatchdogResume() {}
}  // namespace cdc::core

static bool g_locked = false;
static uint32_t g_locks = 0;
extern "C" bool usb_applets_locked(void) { return g_locked; }
extern "C" uint32_t usb_applets_lock_count(void) { return g_locks; }
static int g_lockRefusals = 0;
extern "C" void feedback_report(feedback_service_t, feedback_op_t op, feedback_result_t) {
    if (op == FEEDBACK_OP_LOCK_REFUSED) g_lockRefusals++;
}

// Test applet: remembers its commands, chains like PIV, and has a PIN.
//   20 verify, 30 needs the PIN, 01 echo, 02 answers P1 * 16 bytes in parts,
//   03 answers 63C2, 04 one byte with 9100, 05 an error with SW 6A80, 06 is
//   refused by the badge lock.
struct Applet {
    bool verified;
    bool chaining;
    Data chain;
    std::vector<Data> commands;
    uint8_t buffer[4096];
    resp_chain_t out;
};
static Applet g_applet;
static uint8_t g_moreIns = INS_GET_RESPONSE;

static int applet_process(const uint8_t* cmd, size_t len, uint8_t* resp, size_t max) {
    g_applet.commands.emplace_back(cmd, cmd + len);
    apdu_t a;
    if (!apdu_parse(cmd, len, &a)) return (int)apdu_sw(resp, 0x6700);
    if (a.ins == g_moreIns) return resp_chain_get_response(&g_applet.out, &a, resp, max);
    resp_chain_clear(&g_applet.out);
    if (a.ins == INS_SELECT) {
        g_applet.verified = false;
        return (int)apdu_sw(resp, 0x9000);
    }
    if (g_applet.chaining || a.cla == CLA_CHAIN) g_applet.chain.insert(g_applet.chain.end(), a.data, a.data + a.lc);
    if (a.cla == CLA_CHAIN) {
        g_applet.chaining = true;
        return (int)apdu_sw(resp, 0x9000);
    }
    const Data data = g_applet.chaining ? g_applet.chain : Data(a.data, a.data + a.lc);
    g_applet.chaining = false;
    g_applet.chain.clear();
    switch (a.ins) {
        case 0x20: g_applet.verified = true; return (int)apdu_sw(resp, 0x9000);
        case 0x30: return (int)apdu_sw(resp, g_applet.verified ? 0x9000 : 0x6982);
        case 0x01:
            std::copy(data.begin(), data.end(), g_applet.buffer);
            return resp_chain_emit(&g_applet.out, data.size(), a.le, resp, max);
        case 0x02:
            memset(g_applet.buffer, 0x5A, a.p1 * 16u);
            return resp_chain_emit(&g_applet.out, a.p1 * 16u, a.le, resp, max);
        case 0x03: return (int)apdu_sw(resp, 0x63C2);
        case 0x04: resp[0] = 0x07; return 1 + (int)apdu_sw(resp + 1, 0x9100);
        case 0x06: return (int)apdu_sw(resp, 0x9000);
        default: return (int)apdu_sw(resp, 0x6A80);
    }
}
static void applet_deselect(void) {
    g_applet.verified = false;
    g_applet.chaining = false;
    g_applet.chain.clear();
    resp_chain_clear(&g_applet.out);
}
static bool applet_refused(const apdu_t* a) { return a->ins == 0x06; }

static const uint8_t kAid[] = {0xF0, 1, 2, 3, 4, 5};
static const uint8_t kOtherAid[] = {0xF1, 1, 2, 3, 4, 5};
static scard_applet_t test_applet() {
    return {"test", kAid, sizeof(kAid), applet_process, applet_deselect, applet_refused, FEEDBACK_SVC_USB, g_moreIns};
}
static const scard_applet_t kOther = {"other", kOtherAid, sizeof(kOtherAid),
                                      [](const uint8_t*, size_t, uint8_t* resp, size_t) { return (int)apdu_sw(resp, 0x9000); },
                                      nullptr, nullptr, FEEDBACK_SVC_USB, 0};

struct Reply {
    Data data;
    uint16_t sw;
};

static Reply transmit(const Data& apdu) {
    uint8_t resp[258];
    const int n = scard_dispatch_apdu(apdu.data(), apdu.size(), resp, sizeof(resp));
    TEST_ASSERT_GREATER_OR_EQUAL(2, n);
    return {Data(resp, resp + n - 2), (uint16_t)(resp[n - 2] << 8 | resp[n - 1])};
}

static Reply send(uint8_t cla, uint8_t ins, uint8_t p1, uint8_t p2, const Data& data = {}, int le = -1) {
    size_t pos = 0;
    for (; data.size() - pos > 255; pos += 255) {
        Data block = {(uint8_t)(cla | 0x10), ins, p1, p2, 255};
        block.insert(block.end(), data.begin() + pos, data.begin() + pos + 255);
        const Reply r = transmit(block);
        if (r.sw != 0x9000) return r;
    }
    Data last = {cla, ins, p1, p2};
    if (data.size() > pos) last.push_back((uint8_t)(data.size() - pos));
    last.insert(last.end(), data.begin() + pos, data.end());
    if (le >= 0) last.push_back((uint8_t)le);
    Reply r = transmit(last);
    Data all = r.data;
    while (r.sw >> 8 == 0x61) {
        r = transmit({0x00, g_moreIns, 0, 0, 0});
        all.insert(all.end(), r.data.begin(), r.data.end());
    }
    return {all, r.sw};
}

static Reply select(const Data& aid) { return send(0, INS_SELECT, 4, 0, aid); }
static Data aid(const uint8_t (&a)[6]) { return Data(a, a + 6); }
static const Data kDomain = {0xA0, 0, 0, 1, 0x51, 0, 0, 0};

static Data mac_of(const uint8_t* key, const Data& in) {
    Data mac(16);
    TEST_ASSERT_TRUE(cdc::crypto::aesCmac(key, 16, in.data(), in.size(), mac.data()));
    return mac;
}
static Data join(std::initializer_list<Data> parts) {
    Data out;
    for (const Data& p : parts) out.insert(out.end(), p.begin(), p.end());
    return out;
}
static const Data kFactoryKey = {0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47,
                                 0x48, 0x49, 0x4A, 0x4B, 0x4C, 0x4D, 0x4E, 0x4F};

/// The host side of an SCP03 session with security level 33.
struct Host {
    cdc::scard::ScpSessionKeys keys;
    Data chaining = Data(16, 0);
    uint32_t counter = 0;

    static Host open(const Data& key = kFactoryKey, uint8_t kvn = 0) {
        Host h;
        const Data challenge(8, 0x11);
        const Reply init = ::send(0x80, 0x50, kvn, 0, challenge);
        TEST_ASSERT_EQUAL_HEX16(0x9000, init.sw);
        TEST_ASSERT_EQUAL(29, init.data.size());
        const Data context = join({challenge, Data(init.data.begin() + 13, init.data.begin() + 21)});
        TEST_ASSERT_TRUE(cdc::scard::scp03SessionKeys(key.data(), key.data(), context.data(), &h.keys));
        Data cryptogram(8);
        TEST_ASSERT_TRUE(cdc::scard::scp03Cryptogram(h.keys.mac, cdc::scard::ScpCryptogram::Host, context.data(), cryptogram.data()));
        h.chaining = mac_of(h.keys.mac, join({h.chaining, {0x84, 0x82, 0x33, 0, 16}, cryptogram}));
        const Reply auth = ::send(0x84, 0x82, 0x33, 0, join({cryptogram, Data(h.chaining.begin(), h.chaining.begin() + 8)}));
        TEST_ASSERT_EQUAL_HEX16(0x9000, auth.sw);
        return h;
    }

    Data iv(bool response) const {
        Data block(16);
        block[0] = response ? 0x80 : 0;
        block[15] = (uint8_t)counter;
        Data out(16);
        TEST_ASSERT_TRUE(cdc::crypto::aesEncryptBlock(keys.enc, 16, block.data(), out.data()));
        return out;
    }

    Data protect(uint8_t cla, uint8_t ins, uint8_t p1, uint8_t p2, Data data) {
        ++counter;
        data.push_back(0x80);
        while (data.size() % 16 != 0) data.push_back(0);
        TEST_ASSERT_TRUE(cdc::crypto::aesCbcEncrypt(keys.enc, 16, iv(false).data(), data.data(), data.size(), data.data()));
        const size_t size = data.size() + 8;
        const Data lc = size > 255 ? Data{0, (uint8_t)(size >> 8), (uint8_t)size} : Data{(uint8_t)size};
        chaining = mac_of(keys.mac, join({chaining, {(uint8_t)(cla | 4), ins, p1, p2}, lc, data}));
        return join({data, Data(chaining.begin(), chaining.begin() + 8)});
    }

    Reply reveal(Reply r) const {
        if (r.data.empty()) {
            // Only an error may come without a MAC.
            TEST_ASSERT_TRUE(r.sw != 0x9000 && r.sw >> 8 != 0x62 && r.sw >> 8 != 0x63);
            return r;
        }
        Data body(r.data.begin(), r.data.end() - 8);
        const Data mac = mac_of(keys.rmac, join({chaining, body, {(uint8_t)(r.sw >> 8), (uint8_t)r.sw}}));
        TEST_ASSERT_EQUAL_HEX8_ARRAY(mac.data(), r.data.data() + body.size(), 8);
        if (body.empty()) return {{}, r.sw};
        TEST_ASSERT_TRUE(cdc::crypto::aesCbcDecrypt(keys.enc, 16, iv(true).data(), body.data(), body.size(), body.data()));
        while (body.back() == 0) body.pop_back();
        TEST_ASSERT_EQUAL_HEX8(0x80, body.back());
        body.pop_back();
        return {body, r.sw};
    }

    Reply send(uint8_t cla, uint8_t ins, uint8_t p1 = 0, uint8_t p2 = 0, const Data& data = {}, int le = -1) {
        return reveal(::send((uint8_t)(cla | 4), ins, p1, p2, protect(cla, ins, p1, p2, data), le));
    }
};

static int g_changePrompts = 0;
static int g_resetPrompts = 0;
static bool g_userConfirms = true;

static void expect(uint16_t sw, const Reply& r) { TEST_ASSERT_EQUAL_HEX16(sw, r.sw); }

void setUp(void) {
    scard_reset();
    scard_unregister_applet("test");
    scard_unregister_applet("sd");
    scard_unregister_applet("other");
    scard_set_filter(nullptr);
    keystore_fake::clear();
    s_element.answers = true;
    g_locked = false;
    g_userConfirms = true;
    g_changePrompts = g_resetPrompts = g_lockRefusals = 0;
    g_moreIns = INS_GET_RESPONSE;
    g_applet.out = {g_applet.buffer, 0, 0};
    applet_deselect();
    scard_sd_init([](scard_sd_confirm_t what) {
        ++(what == SCARD_SD_RESET ? g_resetPrompts : g_changePrompts);
        return g_userConfirms;
    });
    const scard_applet_t applet = test_applet();
    TEST_ASSERT_TRUE(scard_register_applet(&applet, false));
    TEST_ASSERT_TRUE(scard_register_applet(&kOther, false));
    TEST_ASSERT_TRUE(scard_register_applet(scard_sd_applet(), false));
    expect(0x9000, select(aid(kAid)));
    g_applet.commands.clear();
}
void tearDown(void) {}

static void test_applet_sees_the_same_command() {
    struct Case {
        size_t len;
        int le;
    };
    for (const Case c : {Case{0, -1}, {0, 0}, {0, 5}, {1, -1}, {1, 7}, {239, 0}, {255, -1}, {255, 0}}) {
        expect(0x9000, select(aid(kAid)));
        const Data data(c.len, 0x5C);
        g_applet.commands.clear();
        const Reply plain = send(0, 0x01, 0x12, 0x34, data, c.le);
        const Data expected = g_applet.commands.at(0);
        expect(0x9000, select(aid(kAid)));
        Host h = Host::open();
        g_applet.commands.clear();
        const Reply secured = h.send(0, 0x01, 0x12, 0x34, data, c.le);
        TEST_ASSERT_TRUE(g_applet.commands.at(0) == expected);
        TEST_ASSERT_TRUE(plain.data == data && secured.data == data);
        TEST_ASSERT_EQUAL_HEX16(plain.sw, secured.sw);
    }
    // A chain reaches the applet as one extended command.
    Host h = Host::open();
    const Data data(3000, 0x5C);
    g_applet.commands.clear();
    const Reply r = h.send(0x80, 0x01, 0, 0, data);
    TEST_ASSERT_TRUE(r.data == data);
    apdu_t a;
    TEST_ASSERT_TRUE(apdu_parse(g_applet.commands.at(0).data(), g_applet.commands.at(0).size(), &a));
    TEST_ASSERT_TRUE(a.cla == 0x80 && a.lc == 3000 && a.extended);
}

static void test_responses_and_status_words() {
    for (const uint8_t ins : {(uint8_t)INS_GET_RESPONSE, (uint8_t)0xA5}) {
        g_moreIns = ins;
        scard_unregister_applet("test");
        const scard_applet_t applet = test_applet();
        TEST_ASSERT_TRUE(scard_register_applet(&applet, false));
        expect(0x9000, select(aid(kAid)));
        Host h = Host::open();
        for (const uint8_t size : {1, 15, 16, 17, 255}) {
            const Reply r = h.send(0, 0x02, size);
            expect(0x9000, r);
            TEST_ASSERT_TRUE(r.data == Data(size * 16u, 0x5A));
        }
        expect(0x63C2, h.send(0, 0x03));
        const Reply pending = h.send(0, 0x04);
        expect(0x9100, pending);
        TEST_ASSERT_TRUE(pending.data == Data{7});
        const Reply error = h.send(0, 0x05);
        expect(0x6A80, error);
        expect(0x9000, h.send(0, 0x30 - 0x10));
        expect(0x9000, h.send(0, 0x30));
    }
}

static void test_grants_end_with_the_channel() {
    const auto opened = [] {
        expect(0x9000, select(aid(kAid)));
        Host h = Host::open();
        expect(0x9000, h.send(0, 0x20));
        expect(0x9000, h.send(0, 0x30));
        return h;
    };
    const auto closed = [](Host& h) {
        TEST_ASSERT_FALSE(scp::open());
        TEST_ASSERT_FALSE(g_applet.verified);
        const size_t before = g_applet.commands.size();
        TEST_ASSERT_NOT_EQUAL(0x9000, send(4, 0x30, 0, 0, h.protect(0, 0x30, 0, 0, {})).sw);
        TEST_ASSERT_EQUAL(before, g_applet.commands.size());
    };
    // A wrong MAC. The applet stays selected and answers plain commands without the grant.
    Host h = opened();
    Data bad = h.protect(0, 0x30, 0, 0, {});
    bad.back() ^= 1;
    expect(0x6982, send(4, 0x30, 0, 0, bad));
    closed(h);
    expect(0x6982, send(0, 0x30, 0, 0));
    // SELECT of the same, of another and of an unknown application.
    h = opened();
    expect(0x9000, select(aid(kAid)));
    closed(h);
    h = opened();
    expect(0x9000, select(aid(kOtherAid)));
    closed(h);
    h = opened();
    expect(0x6A82, select({1, 2, 3, 4, 5, 6}));
    closed(h);
    expect(0x6982, send(0, 0x30, 0, 0));
    // Card reset, and a lock that has passed by the time of the next command.
    h = opened();
    scard_reset();
    closed(h);
    h = opened();
    g_locks++;
    TEST_ASSERT_NOT_EQUAL(0x9000, h.send(0, 0x30).sw);
    closed(h);
    // The applet goes away.
    h = opened();
    scard_set_filter([](const char* name) { return strcmp(name, "test") != 0; });
    expect(0x6A82, send(4, 0x30, 0, 0, h.protect(0, 0x30, 0, 0, {})));
    closed(h);
    scard_set_filter(nullptr);
    h = opened();
    scard_unregister_applet("test");
    closed(h);
    const scard_applet_t applet = test_applet();
    TEST_ASSERT_TRUE(scard_register_applet(&applet, false));
    // The default applet goes away: the channel of the selected one goes on.
    static const uint8_t kDefaultAid[] = {0xD2, 0x76, 0, 1, 0x24, 1};
    scard_applet_t standard = kOther;
    standard.name = "standard";
    standard.aid = kDefaultAid;
    standard.aid_len = sizeof(kDefaultAid);
    TEST_ASSERT_TRUE(scard_register_applet(&standard, true));
    h = opened();
    scard_unregister_applet("standard");
    TEST_ASSERT_TRUE(scp::open());
    expect(0x6982, send(0, 0x30, 0, 0));
    // A new handshake ends the open channel first.
    h = opened();
    Host next = Host::open();
    expect(0x6982, next.send(0, 0x30));
}

static void test_unprotected_commands_do_not_pass() {
    Host h = Host::open();
    expect(0x9000, h.send(0, 0x20));
    g_applet.commands.clear();
    for (const Data& apdu : std::vector<Data>{{0, 0x30, 0, 0}, {0x80, 0x30, 0, 0}, {0x10, 0x30, 0, 0, 1, 1}, {0x0C, 0x30, 0, 0},
                                              {0x01, 0x30, 0, 0}, {0xFF, 0x30, 0, 0}, {0, 0xC0, 0, 0, 0}, {0, 0x30}, {}}) {
        expect(0x6982, transmit(apdu));
    }
    TEST_ASSERT_EQUAL(0, g_applet.commands.size());
    // The channel is unharmed.
    expect(0x9000, h.send(0, 0x30));
    // GET RESPONSE serves a protected response only, and the next command drops the rest.
    const Data secured = h.protect(0, 0x02, 100, 0, {});
    Data apdu = {4, 0x02, 100, 0, (uint8_t)secured.size()};
    apdu.insert(apdu.end(), secured.begin(), secured.end());
    TEST_ASSERT_EQUAL_HEX8(0x61, transmit(apdu).sw >> 8);
    expect(0x6982, transmit({0, 0xC0, 0, 0, 1, 1}));
    expect(0x9000, h.send(0, 0x30));
    expect(0x6982, transmit({0, 0xC0, 0, 0, 0}));
    // A SELECT inside of the channel is refused and does not reach the applet.
    g_applet.commands.clear();
    expect(0x6985, h.send(0, INS_SELECT, 4, 0, aid(kAid)));
    TEST_ASSERT_EQUAL(0, g_applet.commands.size());
    expect(0x9000, h.send(0, 0x30));
}

static void test_nothing_from_before_the_channel_reaches_into_it() {
    // A chain someone opened before the handshake.
    expect(0x9000, transmit({0x10, 0x01, 0, 0, 4, 'e', 'v', 'i', 'l'}));
    expect(0x9000, transmit({0x00, 0x20, 0, 0}));
    expect(0x9000, transmit({0x10, 0x01, 0, 0, 4, 'e', 'v', 'i', 'l'}));
    Host h = Host::open();
    const Reply r = h.send(0, 0x01, 0, 0, {'g', 'o', 'o', 'd'});
    TEST_ASSERT_TRUE(r.data == Data({'g', 'o', 'o', 'd'}));
    expect(0x6982, h.send(0, 0x30));
    // Without other commands the applet keeps the state of its SELECT.
    expect(0x9000, select(aid(kAid)));
    g_applet.commands.clear();
    Host::open();
    TEST_ASSERT_EQUAL(0, g_applet.commands.size());
    // Blocks of a secured chain do not mix with other commands.
    h = Host::open();
    const Data body = h.protect(0, 0x01, 0, 0, Data(400, 1));
    Data block = {0x14, 0x01, 0, 0, 255};
    block.insert(block.end(), body.begin(), body.begin() + 255);
    expect(0x9000, transmit(block));
    expect(0x6982, h.send(0, 0x20));
    TEST_ASSERT_FALSE(scp::open());
}

static void test_secured_command_without_channel() {
    g_applet.commands.clear();
    expect(0x6982, send(4, 0x30, 0, 0, Data(24, 0)));
    expect(0x6982, send(0x84, 0x30, 0, 0, Data(24, 0)));
    expect(0x6300, send(0x84, 0x82, 0x33, 0, Data(16, 0)));
    // EXTERNAL AUTHENTICATE has to follow INITIALIZE UPDATE at once.
    expect(0x9000, send(0x80, 0x50, 0, 0, Data(8, 1)));
    expect(0x6982, transmit({0, 0x30, 0, 0}));
    expect(0x6300, send(0x84, 0x82, 0x33, 0, Data(16, 0)));
    // Only the plain command reached the applet; the next handshake selected it anew.
    TEST_ASSERT_EQUAL(2, g_applet.commands.size());
    TEST_ASSERT_TRUE(g_applet.commands[0] == Data({0, 0x30, 0, 0}) && g_applet.commands[1][1] == INS_SELECT);
    TEST_ASSERT_FALSE(scp::open());
    expect(0x6700, send(0x80, 0x50, 0, 0, Data(7, 1)));
    s_element.answers = false;
    expect(0x6F00, send(0x80, 0x50, 0, 0, Data(8, 1)));
}

static void test_lock_rule_inside_the_channel() {
    g_locked = true;
    Host h = Host::open();
    expect(0x6985, h.send(0, 0x06));
    TEST_ASSERT_EQUAL(1, g_lockRefusals);
    expect(0x9000, h.send(0, 0x20));
    expect(0x9000, h.send(0, 0x30));
}

static const Data kGenerate = {5, 0xF0, 1, 0};

static void test_security_domain_changes() {
    expect(0x9000, select(kDomain));
    expect(0x6982, send(0x80, 0xF1, 0, 0x13, kGenerate));
    // One confirmation per channel.
    g_userConfirms = false;
    Host h = Host::open();
    expect(0x6985, h.send(0x80, 0xF1, 0, 0x13, kGenerate));
    g_userConfirms = true;
    expect(0x9000, h.send(0x80, 0xF1, 0, 0x13, kGenerate));
    expect(0x6A80, h.send(0x80, 0xF1, 0, 0x13, kGenerate));  // exists
    expect(0x9000, h.send(0x80, 0xF1, 5, 0x13, kGenerate));  // replaced
    TEST_ASSERT_EQUAL(2, g_changePrompts);
    h = Host::open();
    expect(0x9000, h.send(0x80, 0xE4, 0, 0, {0xD0, 1, 0x13, 0xD2, 1, 5}));
    TEST_ASSERT_EQUAL(3, g_changePrompts);
    // Malformed or refused requests ask nothing.
    for (const Data& bad : std::vector<Data>{{}, {5}, {5, 0xF0, 1, 1}, {0x80, 0xF0, 1, 0}, {0, 0xF0, 1, 0}, {5, 0xF0, 1, 0, 0}}) {
        h = Host::open();
        expect(0x6A80, h.send(0x80, 0xF1, 0, 0x13, bad));
    }
    expect(0x6A86, h.send(0x80, 0xF1, 0, 0x10, kGenerate));
    expect(0x6A88, h.send(0x80, 0xF1, 9, 0x13, kGenerate));
    expect(0x6A88, h.send(0x80, 0xE4, 0, 0, {0xD2, 1, 9}));
    for (const Data& bad : std::vector<Data>{{}, {0xD0, 1, 1}, {0xD2, 1, 0}, {0xD2, 2, 1, 1}, {0xD2, 1, 1, 0xD2, 1, 1}, {0xD3, 1, 1}}) {
        expect(0x6A80, h.send(0x80, 0xE4, 0, 0, bad));
    }
    // An allow list belongs to a CA key; elsewhere it would protect nothing.
    expect(0x6A80, h.send(0, 0xE2, 0x90, 0, {0xA6, 4, 0x83, 2, 0x13, 1, 0x70, 3, 0x93, 1, 1}));
    expect(0x6A88, h.send(0, 0xE2, 0x90, 0, {0xA6, 4, 0x83, 2, 0x10, 1, 0x70, 3, 0x93, 1, 1}));
    TEST_ASSERT_EQUAL(3, g_changePrompts);
    // Locked: no change, but the keys can be read.
    g_locked = true;
    expect(0x6985, h.send(0x80, 0xF1, 0, 0x13, kGenerate));
    expect(0x9000, h.send(0, 0xCA, 0, 0xE0));
}

static void test_key_limit_and_full_store() {
    expect(0x9000, select(kDomain));
    Host h = Host::open();
    for (uint8_t kvn = 2; kvn < 16; ++kvn) expect(0x9000, h.send(0x80, 0xF1, 0, 0x13, {kvn, 0xF0, 1, 0}));
    expect(0x6A84, h.send(0x80, 0xF1, 0, 0x13, {16, 0xF0, 1, 0}));
    expect(0x9000, h.send(0x80, 0xE4, 0, 0, {0xD2, 1, 15}));
    keystore_fake::g_writesLeft = 0;
    expect(0x6A84, h.send(0x80, 0xF1, 0, 0x13, {16, 0xF0, 1, 0}));
}

/// Sends failed handshakes for the first key set until something else than 9000 comes.
static Reply fail_handshakes(uint8_t ins, uint8_t p1, uint8_t p2) {
    Reply r = {};
    for (int i = 0; i < 65; ++i) {
        r = send(0x80, ins, p1, p2, Data(8, 0));
        if (r.sw != 0x9000 && r.sw != 0x6A80) break;
    }
    return r;
}

static void test_reset_needs_a_confirmation() {
    expect(0x9000, select(kDomain));
    Host h = Host::open();
    expect(0x9000, h.send(0x80, 0xF1, 0, 0x15, kGenerate));
    const auto before = keystore_fake::g_records.size();
    expect(0x9000, select(kDomain));

    g_userConfirms = false;
    expect(0x6985, fail_handshakes(0x50, 0, 0));
    TEST_ASSERT_EQUAL(1, g_resetPrompts);
    TEST_ASSERT_EQUAL(before, keystore_fake::g_records.size());
    // On the locked badge nobody is asked.
    g_userConfirms = true;
    g_locked = true;
    expect(0x6985, fail_handshakes(0x50, 0, 0));
    TEST_ASSERT_EQUAL(1, g_resetPrompts);
    g_locked = false;

    // Blocked keys come back with a SELECT.
    expect(0x6983, fail_handshakes(0x50, 0, 0));
    expect(0x6983, send(0x80, 0x50, 0, 0, Data(8, 0)));
    expect(0x9000, select(kDomain));
    Host::open();
    // Failures while another applet is selected count nowhere.
    expect(0x9000, select(aid(kAid)));
    for (int i = 0; i < 70; ++i) expect(0x9000, send(0x80, 0x50, 0, 0, Data(8, 0)));

    expect(0x9000, select(kDomain));
    expect(0x6983, fail_handshakes(0x50, 0, 0));
    expect(0x6983, fail_handshakes(0x88, 1, 0x13));
    TEST_ASSERT_EQUAL(before, keystore_fake::g_records.size());
    expect(0x6983, fail_handshakes(0x82, 5, 0x15));
    TEST_ASSERT_EQUAL(3, g_resetPrompts);
    TEST_ASSERT_TRUE(keys::exists({0x01, 0xFF}) && keys::exists({0x13, 0x01}));
    TEST_ASSERT_FALSE(keys::exists({0x15, 5}));
    Host::open();
}

static void test_factory_keys_after_a_power_cut() {
    for (int writes = 0; writes < 8; ++writes) {
        keystore_fake::clear();
        TEST_ASSERT_TRUE(keys::ready());
        keystore_fake::g_writesLeft = writes;
        const bool done = keys::reset();
        keystore_fake::g_writesLeft = -1;
        // The next use finishes what the cut left.
        TEST_ASSERT_TRUE(keys::ready());
        keys::Ref all[keys::MAX];
        TEST_ASSERT_EQUAL(2, keys::list(all));
        uint8_t chain[512];
        size_t len = sizeof(chain);
        TEST_ASSERT_TRUE(keys::loadAttribute({0x13, 1}, keys::Attribute::Chain, chain, &len) == keys::Result::OK);
        TEST_ASSERT_EQUAL(writes >= 9, done);
    }
    // The factory set next to an own one is the rest of an interrupted import.
    keystore_fake::clear();
    TEST_ASSERT_TRUE(keys::ready());
    keys::StaticKeys own = {};
    TEST_ASSERT_TRUE(keys::storeStatic(1, own) == keys::Result::OK);
    TEST_ASSERT_TRUE(keys::exists({keys::KID_SCP03, keys::KVN_FACTORY}));
    expect(0x9000, select(kDomain));
    expect(0x6A88, send(0x80, 0x50, keys::KVN_FACTORY, 0, Data(8, 0)));
    TEST_ASSERT_FALSE(keys::exists({keys::KID_SCP03, keys::KVN_FACTORY}));
    expect(0x9000, send(0x80, 0x50, 0, 0, Data(8, 0)));
    // An unreadable store is left alone.
    const auto before = keystore_fake::g_records.size();
    keystore_fake::g_error = keys::Result::UNAVAILABLE;
    TEST_ASSERT_FALSE(keys::ready());
    expect(0x6985, send(0x80, 0x50, 0, 0, Data(8, 0)));
    keystore_fake::g_error = keys::Result::OK;
    TEST_ASSERT_EQUAL(before, keystore_fake::g_records.size());
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_applet_sees_the_same_command);
    RUN_TEST(test_responses_and_status_words);
    RUN_TEST(test_grants_end_with_the_channel);
    RUN_TEST(test_unprotected_commands_do_not_pass);
    RUN_TEST(test_nothing_from_before_the_channel_reaches_into_it);
    RUN_TEST(test_secured_command_without_channel);
    RUN_TEST(test_lock_rule_inside_the_channel);
    RUN_TEST(test_security_domain_changes);
    RUN_TEST(test_key_limit_and_full_store);
    RUN_TEST(test_reset_needs_a_confirmation);
    RUN_TEST(test_factory_keys_after_a_power_cut);
    return UNITY_END();
}
