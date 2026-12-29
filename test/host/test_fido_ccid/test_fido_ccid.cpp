/**
 * \file
 * \brief Host tests of the FIDO core behind its two transports.
 *
 * Compiles the real sources of the CTAP core, its task and CTAPHID, U2F, the credential storage, the
 * FIDO applet and the APDU dispatcher (fw_*.cpp). The fido2 task is a real
 * thread, the loop of fido2.cpp; user, badge PIN, NVS and secure element are the model of fakes.cpp.
 *   - ISO 7816 framing: SELECT, chains, response parts, status polling, cancel
 *   - what ends a session, and that no state crosses sessions or transports
 *   - malformed requests change nothing and ask the user nothing
 *   - the requests of ykman fido
 *   - credential records of firmware 0.9.4, and its attestation of registrations
 */

#include <unity.h>

#include "attestation_scenario.h"
#include "cdc_core/Crypto.h"
#include "cdc_scard/apdu.h"
#include "cdc_scard/applet.h"
#include "esp_timer.h"
#include "fakes.h"
#include "mod_fido2/FidoApplet.h"
#include "mod_fido2/fido2_storage.h"
#include "mod_fido2/u2f.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <random>
#include <thread>

// --- CBOR ----------------------------------------------------------------------

static Bytes head(uint8_t major, uint64_t v) {
    const uint8_t m = static_cast<uint8_t>(major << 5);
    if (v < 24) return {static_cast<uint8_t>(m | v)};
    if (v < 256) return {static_cast<uint8_t>(m | 24), static_cast<uint8_t>(v)};
    return {static_cast<uint8_t>(m | 25), static_cast<uint8_t>(v >> 8), static_cast<uint8_t>(v)};
}
static Bytes cat(std::initializer_list<Bytes> parts) {
    Bytes out;
    for (const Bytes& p : parts) out.insert(out.end(), p.begin(), p.end());
    return out;
}
static Bytes U(uint64_t v) { return head(0, v); }
static Bytes N(uint64_t v) { return head(1, v - 1); }   // -v
static Bytes B(const Bytes& b) { return cat({head(2, b.size()), b}); }
static Bytes T(const std::string& s) { return cat({head(3, s.size()), Bytes(s.begin(), s.end())}); }
static Bytes A(std::initializer_list<Bytes> items) { return cat({head(4, items.size()), cat(items)}); }
static Bytes M(std::initializer_list<Bytes> keys_and_values) {
    return cat({head(5, keys_and_values.size() / 2), cat(keys_and_values)});
}
static Bytes Bool(bool v) { return {static_cast<uint8_t>(v ? 0xF5 : 0xF4)}; }
static Bytes cmd(uint8_t c, const Bytes& params = {}) { return cat({{c}, params}); }

/// Decoded item; map keys are kept encoded. Decoding fails the test for a map
/// whose keys are not in CTAP canonical order.
struct Value {
    uint8_t major = 0xFF;
    uint64_t num = 0;
    Bytes bytes;
    std::vector<Value> items;
    std::vector<std::pair<Bytes, Value>> map;

    const Value* get(const Bytes& key) const {
        for (const auto& [k, v] : map) {
            if (k == key) return &v;
        }
        return nullptr;
    }
    const Value& at(const Bytes& key) const {
        const Value* v = get(key);
        if (!v) TEST_FAIL_MESSAGE("map key missing");
        return *v;
    }
    std::string text() const { return std::string(bytes.begin(), bytes.end()); }
    bool truth() const { return major == 7 && num == 21; }
};
static Value decode(const Bytes& in, size_t& pos) {
    TEST_ASSERT_LESS_THAN(in.size(), pos);
    Value v;
    v.major = in[pos] >> 5;
    v.num = in[pos] & 0x1F;
    pos++;
    if (v.num >= 24) {
        const size_t n = static_cast<size_t>(1) << (v.num - 24);
        v.num = 0;
        for (size_t i = 0; i < n; i++) v.num = (v.num << 8) | in.at(pos++);
    }
    if (v.major == 2 || v.major == 3) {
        TEST_ASSERT_TRUE(pos + v.num <= in.size());
        v.bytes.assign(in.begin() + pos, in.begin() + pos + v.num);
        pos += v.num;
    } else if (v.major == 4) {
        for (uint64_t i = 0; i < v.num; i++) v.items.push_back(decode(in, pos));
    } else if (v.major == 5) {
        for (uint64_t i = 0; i < v.num; i++) {
            const size_t start = pos;
            decode(in, pos);
            Bytes key(in.begin() + start, in.begin() + pos);
            if (!v.map.empty()) {
                const Bytes& last = v.map.back().first;
                TEST_ASSERT_TRUE_MESSAGE(last.size() < key.size() || (last.size() == key.size() && last < key),
                                         "map keys not canonical");
            }
            v.map.emplace_back(key, decode(in, pos));
        }
    }
    return v;
}

// --- hosts ---------------------------------------------------------------------

struct Response {
    uint8_t status;
    Value body;
};
static Response parse(const Bytes& raw) {
    TEST_ASSERT_TRUE(!raw.empty());
    Response r = {raw[0], {}};
    if (raw.size() > 1) {
        TEST_ASSERT_EQUAL_HEX8(0, raw[0]);
        const Bytes body(raw.begin() + 1, raw.end());
        size_t pos = 0;
        r.body = decode(body, pos);
        TEST_ASSERT_EQUAL_size_t(body.size(), pos);
    }
    return r;
}

struct Reply {
    Bytes data;
    uint16_t sw;
};
static Reply apdu(const Bytes& raw) {
    static uint8_t resp[2058];
    const int n = scard_dispatch_apdu(raw.data(), raw.size(), resp, sizeof(resp));
    TEST_ASSERT_GREATER_OR_EQUAL(2, n);
    return {Bytes(resp, resp + n - 2), static_cast<uint16_t>((resp[n - 2] << 8) | resp[n - 1])};
}
/// Short APDU without Le, as ykman 5 sends it.
static Bytes short_apdu(uint8_t cla, uint8_t ins, uint8_t p1, uint8_t p2, const Bytes& data = {}) {
    if (data.empty()) return {cla, ins, p1, p2};
    return cat({{cla, ins, p1, p2, static_cast<uint8_t>(data.size())}, data});
}
static Reply select_fido() {
    return apdu({0x00, 0xA4, 0x04, 0x00, 0x08, 0xA0, 0x00, 0x00, 0x06, 0x47, 0x2F, 0x00, 0x01});
}

/// Sends one request in short APDUs with chaining, as yubikit does, and
/// returns the first answer of the last block.
static Reply send_blocks(const Bytes& request, uint8_t p1 = 0x80) {
    size_t pos = 0;
    while (request.size() - pos > 255) {
        const Reply r = apdu(short_apdu(0x90, 0x10, p1, 0, Bytes(request.begin() + pos, request.begin() + pos + 255)));
        TEST_ASSERT_EQUAL_HEX16(0x9000, r.sw);
        TEST_ASSERT_TRUE(r.data.empty());
        pos += 255;
    }
    return apdu(short_apdu(0x80, 0x10, p1, 0, Bytes(request.begin() + pos, request.end())));
}
/// Collects a response sent in parts and polls a pending one.
static Bytes finish(Reply r) {
    for (int polls = 0; r.sw == 0x9100; polls++) {
        TEST_ASSERT_LESS_THAN(200, polls);
        TEST_ASSERT_EQUAL_size_t(1, r.data.size());
        r = apdu(short_apdu(0x80, 0x11, 0, 0));
    }
    Bytes out = r.data;
    while ((r.sw >> 8) == 0x61) {
        r = apdu({0x00, 0xC0, 0x00, 0x00, 0x00});
        out.insert(out.end(), r.data.begin(), r.data.end());
    }
    TEST_ASSERT_EQUAL_HEX16(0x9000, r.sw);
    return out;
}

using Host = std::function<Bytes(const Bytes&)>;
static Bytes ccid(const Bytes& request) { return finish(send_blocks(request)); }

static void hid_keepalive(uint8_t) {}
static bool hid_cancelled() { return false; }
static bool hid_valid() { return true; }
static const ctap_transport_t kHid = {hid_keepalive, hid_cancelled, hid_valid};
static Host hid_channel(uint32_t cid) {
    return [cid](const Bytes& request) {
        Bytes out(CTAP_MAX_MSG_SIZE);
        uint16_t len = CTAP_MAX_MSG_SIZE;
        on_task([&] {
            ctap2_begin_request(&kHid, CTAP_SESSION_HID, cid);
            ctap2_process_command(request.data(), static_cast<uint16_t>(request.size()), out.data(), &len);
        });
        out.resize(len);
        return out;
    };
}
static const Host hid = hid_channel(1);

static Bytes hmac256(const Bytes& key, const Bytes& msg) {
    Bytes out(32);
    TEST_ASSERT_TRUE(cdc::crypto::hmac(cdc::crypto::Hash::Sha256, key.data(), key.size(), msg.data(), msg.size(), out.data()));
    return out;
}
static Bytes sha256(const std::string& s) {
    Bytes out(32);
    TEST_ASSERT_TRUE(cdc::crypto::sha256(s.data(), s.size(), out.data()));
    return out;
}

/// Platform side of pinUvAuthProtocol 2.
struct Platform {
    Bytes hmac_key = Bytes(32), aes_key = Bytes(32), cose;

    explicit Platform(const Host& host) {
        const Response r = parse(host(cmd(0x06, M({U(1), U(2), U(2), U(2)}))));
        TEST_ASSERT_EQUAL_HEX8(0, r.status);
        const Value& key = r.body.at(U(1));
        uint8_t scalar[32] = {42}, point[65], peer[65] = {4}, z[32];
        memcpy(peer + 1, key.at(N(2)).bytes.data(), 32);
        memcpy(peer + 33, key.at(N(3)).bytes.data(), 32);
        TEST_ASSERT_TRUE(cdc::crypto::p256PublicKey(scalar, point) && cdc::crypto::p256Ecdh(scalar, peer, z));
        const auto derive = [&z](const char* info, Bytes& out) {
            return cdc::crypto::hkdfSha256(nullptr, 0, z, 32, reinterpret_cast<const uint8_t*>(info), strlen(info), out.data(), 32);
        };
        TEST_ASSERT_TRUE(derive("CTAP2 HMAC key", hmac_key) && derive("CTAP2 AES key", aes_key));
        cose = M({U(1), U(2), U(3), N(25), N(1), U(1), N(2), B(Bytes(point + 1, point + 33)), N(3), B(Bytes(point + 33, point + 65))});
    }
    Bytes encrypt(const Bytes& in) const {
        Bytes out(16 + in.size());
        std::fill(out.begin(), out.begin() + 16, 0x5A);
        TEST_ASSERT_TRUE(cdc::crypto::aesCbcEncrypt(aes_key.data(), 32, out.data(), in.data(), in.size(), out.data() + 16));
        return out;
    }
    Bytes decrypt(const Bytes& in) const {
        Bytes out(in.size() - 16);
        TEST_ASSERT_TRUE(cdc::crypto::aesCbcDecrypt(aes_key.data(), 32, in.data(), in.data() + 16, out.size(), out.data()));
        return out;
    }
    Bytes pin_hash_enc(const std::string& pin) const {
        Bytes h = sha256(pin);
        h.resize(16);
        return encrypt(h);
    }
};

enum : uint8_t { MC = 0x01, GA = 0x02, CM = 0x04, BE = 0x08, LBW = 0x10, ACFG = 0x20 };

static Response request_token(const Host& host, const Platform& p, const std::string& pin, uint8_t permissions) {
    return parse(host(cmd(0x06, M({U(1), U(2), U(2), U(9), U(3), p.cose, U(6), B(p.pin_hash_enc(pin)), U(9), U(permissions)}))));
}
static Bytes token(const Host& host, uint8_t permissions) {
    const Platform p(host);
    const Response r = request_token(host, p, g.pin, permissions);
    TEST_ASSERT_EQUAL_HEX8(0, r.status);
    return p.decrypt(r.body.at(U(2)).bytes);
}

static const Bytes kHash(32, 0x11);

/// makeCredential of a discoverable credential; `extra` holds the encoded
/// members behind the options, `ext` the extensions map.
static Bytes make_credential(const std::string& rp, const Bytes& user, const Bytes& tok, const Bytes& ext = {}, uint64_t ep = 0) {
    std::vector<std::pair<uint64_t, Bytes>> m = {
        {1, B(kHash)},
        {2, M({T("id"), T(rp)})},
        {3, user},
        {4, A({M({T("alg"), N(7), T("type"), T("public-key")})})},
    };
    if (!ext.empty()) m.push_back({6, ext});
    m.push_back({7, M({T("rk"), Bool(true)})});
    if (!tok.empty()) {
        m.push_back({8, B(hmac256(tok, kHash))});
        m.push_back({9, U(2)});
    }
    if (ep) m.push_back({10, U(ep)});
    Bytes out = head(5, m.size());
    for (const auto& [k, v] : m) out = cat({out, U(k), v});
    return cmd(0x01, out);
}
static Bytes user_entity(const std::string& id, const std::string& name, const std::string& display = "") {
    if (display.empty()) return M({T("id"), B(Bytes(id.begin(), id.end())), T("name"), T(name)});
    return M({T("id"), B(Bytes(id.begin(), id.end())), T("name"), T(name), T("displayName"), T(display)});
}
static Response register_user(const Host& host, const std::string& rp, const std::string& id, const std::string& name,
                              const std::string& display = "") {
    const Bytes tok = g.pin.empty() ? Bytes() : token(host, MC);
    const Response r = parse(host(make_credential(rp, user_entity(id, name, display), tok)));
    TEST_ASSERT_EQUAL_HEX8(0, r.status);
    return r;
}
static Bytes get_assertion(const std::string& rp, const Bytes& tok = {}) {
    if (tok.empty()) return cmd(0x02, M({U(1), T(rp), U(2), B(kHash)}));
    return cmd(0x02, M({U(1), T(rp), U(2), B(kHash), U(6), B(hmac256(tok, kHash)), U(7), U(2)}));
}

static Bytes cred_mgmt(uint8_t sub, const Bytes& params, const Bytes& tok) {
    const Bytes mac = B(hmac256(tok, cat({{sub}, params})));
    if (params.empty()) return cmd(0x0A, M({U(1), U(sub), U(3), U(2), U(4), mac}));
    return cmd(0x0A, M({U(1), U(sub), U(2), params, U(3), U(2), U(4), mac}));
}
static Bytes config(uint8_t sub, const Bytes& params, const Bytes& tok) {
    const Bytes mac = B(hmac256(tok, cat({Bytes(32, 0xFF), {0x0D, sub}, params})));
    if (params.empty()) return cmd(0x0D, M({U(1), U(sub), U(3), U(2), U(4), mac}));
    return cmd(0x0D, M({U(1), U(sub), U(2), params, U(3), U(2), U(4), mac}));
}
static Value info(const Host& host) {
    const Response r = parse(host(cmd(0x04)));
    TEST_ASSERT_EQUAL_HEX8(0, r.status);
    return r.body;
}
static Value first_credential(const Host& host, const std::string& rp, const Bytes& tok) {
    const Response r = parse(host(cred_mgmt(0x04, M({U(1), B(sha256(rp))}), tok)));
    TEST_ASSERT_EQUAL_HEX8(0, r.status);
    return r.body;
}

static void wait_for_prompt(int count) {
    for (int i = 0; i < 2000 && g.prompts < count; i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    TEST_ASSERT_EQUAL_INT(count, g.prompts.load());
}

void setUp() {
    scard_reset();
    fakes_boot();
    TEST_ASSERT_EQUAL_HEX16(0x9000, select_fido().sw);
}
void tearDown() {}

// --- framing ---------------------------------------------------------------------

static void test_select_names_the_version() {
    TEST_ASSERT_TRUE(select_fido().data == Bytes({'U', '2', 'F', '_', 'V', '2'}));
    TEST_ASSERT_TRUE(fido2_storage_set_always_uv(true));
    TEST_ASSERT_TRUE(select_fido().data == Bytes({'F', 'I', 'D', 'O', '_', '2', '_', '0'}));
}

static void test_unknown_instructions_and_parameters() {
    TEST_ASSERT_EQUAL_HEX16(0x6D00, apdu({0x00, 0xCA, 0x00, 0x00}).sw);
    TEST_ASSERT_EQUAL_HEX16(0x6D00, apdu({0x80, 0x55, 0x00, 0x00}).sw);
    TEST_ASSERT_EQUAL_HEX16(0x6982, apdu({0x84, 0x10, 0x00, 0x00, 0x01, 0x04}).sw);
    TEST_ASSERT_EQUAL_HEX16(0x6A86, apdu({0x80, 0x10, 0x01, 0x00, 0x01, 0x04}).sw);
    TEST_ASSERT_EQUAL_HEX16(0x6A86, apdu({0x80, 0x10, 0x80, 0x01, 0x01, 0x04}).sw);
    TEST_ASSERT_EQUAL_HEX16(0x6A86, apdu({0x80, 0x11, 0x12, 0x00}).sw);
    TEST_ASSERT_EQUAL_HEX16(0x6700, apdu({0x80, 0x10, 0x80, 0x00}).sw);
    TEST_ASSERT_EQUAL_HEX16(0x6700, apdu({0x80, 0x10, 0x80, 0x00, 0x05, 0x04}).sw);
    TEST_ASSERT_EQUAL_HEX16(0x6985, apdu({0x80, 0x11, 0x00, 0x00}).sw);
    TEST_ASSERT_EQUAL_HEX16(0x6985, apdu({0x00, 0xC0, 0x00, 0x00, 0x00}).sw);
}

static void test_control_end_closes_the_session() {
    TEST_ASSERT_EQUAL_HEX16(0x9000, apdu({0x80, 0x12, 0x01, 0x00}).sw);
    TEST_ASSERT_EQUAL_HEX16(0x6985, apdu({0x80, 0x10, 0x80, 0x00, 0x01, 0x04}).sw);
    TEST_ASSERT_EQUAL_HEX16(0x9000, select_fido().sw);
    TEST_ASSERT_EQUAL_HEX16(0x9000, apdu({0x80, 0x10, 0x00, 0x00, 0x00, 0x00, 0x01, 0x04, 0x00, 0x00}).sw);
}

static void test_get_info_is_the_same_on_both_transports_and_in_every_framing() {
    const Bytes expected = hid(cmd(0x04));
    TEST_ASSERT_TRUE(expected == ccid(cmd(0x04)));
    TEST_ASSERT_TRUE(expected == finish(send_blocks(cmd(0x04), 0x00)));

    // Short Le: parts of at most 256 bytes. Extended Le: one answer.
    Reply r = send_blocks(cmd(0x04));
    TEST_ASSERT_EQUAL_size_t(256, r.data.size());
    TEST_ASSERT_EQUAL_HEX16(0x6100 | (expected.size() - 256), r.sw);
    r = apdu({0x80, 0xC0, 0x00, 0x00, 0x00});
    TEST_ASSERT_EQUAL_HEX16(0x9000, r.sw);
    TEST_ASSERT_EQUAL_size_t(expected.size() - 256, r.data.size());
    r = apdu({0x80, 0x10, 0x80, 0x00, 0x00, 0x00, 0x01, 0x04, 0x00, 0x00});
    TEST_ASSERT_EQUAL_HEX16(0x9000, r.sw);
    TEST_ASSERT_TRUE(expected == r.data);

    // A command in between drops the rest.
    TEST_ASSERT_EQUAL_HEX16(0x6100, send_blocks(cmd(0x04)).sw & 0xFF00);
    TEST_ASSERT_EQUAL_HEX16(0x6985, apdu({0x80, 0x11, 0x00, 0x00}).sw);
    TEST_ASSERT_EQUAL_HEX16(0x6985, apdu({0x00, 0xC0, 0x00, 0x00, 0x00}).sw);
}

static void test_chain_is_dropped_by_other_commands_and_limited() {
    // getInfo sent as the second half of an interrupted chain runs alone.
    TEST_ASSERT_EQUAL_HEX16(0x9000, apdu({0x90, 0x10, 0x80, 0x00, 0x01, 0x07}).sw);
    TEST_ASSERT_EQUAL_HEX16(0x6985, apdu({0x80, 0x11, 0x00, 0x00}).sw);
    TEST_ASSERT_EQUAL_HEX8(0, ccid(cmd(0x04))[0]);
    TEST_ASSERT_EQUAL_INT(0, g.prompts.load());
    TEST_ASSERT_EQUAL_HEX16(0x9000, apdu({0x90, 0x10, 0x80, 0x00, 0x01, 0x07}).sw);
    select_fido();
    TEST_ASSERT_EQUAL_HEX8(0, ccid(cmd(0x04))[0]);
    TEST_ASSERT_EQUAL_INT(0, g.prompts.load());

    // 2048 bytes fit, one more ends the chain. Unknown members are skipped.
    const Bytes fill(255, 0x00);
    for (int i = 0; i < 8; i++) TEST_ASSERT_EQUAL_HEX16(0x9000, apdu(short_apdu(0x90, 0x10, 0x80, 0, fill)).sw);
    TEST_ASSERT_EQUAL_HEX16(0x6700, apdu(short_apdu(0x90, 0x10, 0x80, 0, Bytes(9, 0))).sw);
    TEST_ASSERT_EQUAL_HEX8(0, ccid(cmd(0x04))[0]);
    TEST_ASSERT_EQUAL_HEX16(0x6700, apdu(cat({{0x80, 0x10, 0x80, 0x00, 0x00, 0x08, 0x01}, Bytes(2049, 0)})).sw);
    Bytes large = cmd(0x0B);
    large.resize(CTAP_MAX_MSG_SIZE);
    TEST_ASSERT_EQUAL_HEX8(0, ccid(large)[0]);
}

// --- pending requests ---------------------------------------------------------------

static void test_pending_request_reports_status_until_the_touch() {
    g.user = User::Wait;
    Reply r = send_blocks(cmd(0x0B));
    TEST_ASSERT_EQUAL_HEX16(0x9100, r.sw);
    TEST_ASSERT_TRUE(r.data == Bytes({CTAP_STATUS_UPNEEDED}));
    r = apdu({0x80, 0x11, 0x00, 0x00});
    TEST_ASSERT_EQUAL_HEX16(0x9100, r.sw);
    TEST_ASSERT_TRUE(r.data == Bytes({CTAP_STATUS_UPNEEDED}));
    g.user = User::Approve;
    TEST_ASSERT_TRUE(finish(apdu({0x80, 0x11, 0x00, 0x00})) == Bytes({CTAP2_OK}));
    // The response is handed out once.
    TEST_ASSERT_EQUAL_HEX16(0x6985, apdu({0x80, 0x11, 0x00, 0x00}).sw);
}

static void test_cancel_ends_the_pending_request() {
    g.user = User::Wait;
    TEST_ASSERT_EQUAL_HEX16(0x9100, send_blocks(cmd(0x0B)).sw);
    TEST_ASSERT_TRUE(finish(apdu({0x80, 0x11, 0x11, 0x00})) == Bytes({CTAP2_ERR_KEEPALIVE_CANCEL}));
    // The cancel belongs to that request.
    g.user = User::Approve;
    TEST_ASSERT_TRUE(ccid(cmd(0x0B)) == Bytes({CTAP2_OK}));
}

static void test_new_command_replaces_the_pending_request() {
    g.user = User::Wait;
    TEST_ASSERT_EQUAL_HEX16(0x9100, send_blocks(cmd(0x0B)).sw);
    TEST_ASSERT_EQUAL_HEX8(0, ccid(cmd(0x04))[0]);
    TEST_ASSERT_EQUAL_INT(1, g.prompts.load());
}

static void test_host_without_polling_gets_the_answer_in_one_command() {
    g.user = User::Wait;
    std::thread user([] {
        wait_for_prompt(1);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        g.user = User::Approve;
    });
    const Reply r = send_blocks(cmd(0x0B), 0x00);
    user.join();
    TEST_ASSERT_EQUAL_HEX16(0x9000, r.sw);
    TEST_ASSERT_TRUE(r.data == Bytes({CTAP2_OK}));
}

static void test_blocking_command_yields_to_the_main_task() {
    g.user = User::Wait;
    std::thread main_task([] {
        wait_for_prompt(1);
        scard_run_exclusive([](void*) {}, nullptr);
    });
    TEST_ASSERT_EQUAL_HEX16(0x6985, send_blocks(cmd(0x0B), 0x00).sw);
    main_task.join();
    TEST_ASSERT_EQUAL_HEX8(0, ccid(cmd(0x04))[0]);
}

static void test_ended_session_cancels_its_prompt_and_keeps_its_response() {
    // Every way a session ends: SELECT, END, card reset, lock.
    const std::function<void()> ends[] = {
        [] { select_fido(); },
        [] { apdu({0x80, 0x12, 0x01, 0x00}); },
        [] { scard_reset(); },
        [] {
            g.locks++;
            apdu({0x80, 0x11, 0x00, 0x00});
        },
    };
    for (const auto& end : ends) {
        select_fido();
        const int before = g.prompts;
        g.user = User::Wait;
        TEST_ASSERT_EQUAL_HEX16(0x9100, send_blocks(cmd(0x0B)).sw);
        wait_for_prompt(before + 1);
        end();
        on_task([] {});     // the prompt closed without an answer
        select_fido();
        TEST_ASSERT_EQUAL_HEX16(0x6985, apdu({0x80, 0x11, 0x00, 0x00}).sw);

        // A finished response nobody fetched is not handed to the next session.
        g.user = User::Wait;
        TEST_ASSERT_EQUAL_HEX16(0x9100, send_blocks(cmd(0x0B)).sw);
        g.user = User::Approve;
        on_task([] {});
        end();
        select_fido();
        TEST_ASSERT_EQUAL_HEX16(0x6985, apdu({0x80, 0x11, 0x00, 0x00}).sw);
    }
}

// --- one authenticator state, bound to its session ------------------------------------

static void expect_token(const Host& host, const Bytes& tok, bool works) {
    TEST_ASSERT_EQUAL_HEX8(works ? CTAP2_OK : CTAP2_ERR_PIN_AUTH_INVALID, parse(host(cred_mgmt(0x01, {}, tok))).status);
}

static void test_token_serves_only_its_session() {
    g.pin = "1234";
    const Bytes ccid_token = token(ccid, CM);
    expect_token(ccid, ccid_token, true);
    expect_token(hid, ccid_token, false);
    expect_token(ccid, ccid_token, true);   // the other transport did not end it
    select_fido();
    expect_token(ccid, ccid_token, false);

    const Bytes hid_token = token(hid, CM);
    expect_token(ccid, hid_token, false);
    select_fido();
    expect_token(hid, hid_token, true);     // the end of a CCID session leaves it

    // The authenticator holds one token: a new one replaces it.
    token(ccid, CM);
    expect_token(hid, hid_token, false);
}

static void test_token_ends_with_lock_pin_change_and_time() {
    g.pin = "1234";
    Bytes tok = token(hid, CM);
    ctap2_revoke_token();
    expect_token(hid, tok, false);

    tok = token(ccid, CM);
    g.locks++;
    TEST_ASSERT_EQUAL_HEX16(0x6A82, apdu({0x80, 0x10, 0x80, 0x00, 0x01, 0x04}).sw);  // the lock reset the card
    select_fido();
    expect_token(ccid, tok, false);

    tok = token(ccid, CM);
    g_now_us += 31LL * 1000 * 1000;
    expect_token(ccid, tok, false);
}

static void test_get_next_assertion_stays_with_its_session() {
    register_user(hid, "example.com", "a", "alice");
    register_user(hid, "example.com", "b", "bob");
    const Bytes next = cmd(0x08);

    const auto begin = [](const Host& host) {
        TEST_ASSERT_EQUAL_UINT64(2, parse(host(get_assertion("example.com"))).body.at(U(5)).num);
    };
    begin(ccid);
    TEST_ASSERT_EQUAL_HEX8(CTAP2_OK, ccid(next)[0]);
    TEST_ASSERT_EQUAL_HEX8(CTAP2_ERR_NOT_ALLOWED, ccid(next)[0]);
    begin(ccid);
    TEST_ASSERT_EQUAL_HEX8(CTAP2_ERR_NOT_ALLOWED, hid(next)[0]);
    begin(hid);
    TEST_ASSERT_EQUAL_HEX8(CTAP2_ERR_NOT_ALLOWED, ccid(next)[0]);
    begin(hid);
    TEST_ASSERT_EQUAL_HEX8(CTAP2_ERR_NOT_ALLOWED, hid_channel(2)(next)[0]);
    begin(ccid);
    select_fido();
    TEST_ASSERT_EQUAL_HEX8(CTAP2_ERR_NOT_ALLOWED, ccid(next)[0]);
    begin(ccid);
    scard_reset();
    select_fido();
    TEST_ASSERT_EQUAL_HEX8(CTAP2_ERR_NOT_ALLOWED, ccid(next)[0]);
}

static void test_enumeration_stays_with_its_session() {
    g.pin = "1234";
    for (const char* rp : {"a.example", "b.example", "c.example"}) register_user(hid, rp, "u", "user");
    const Bytes next = cmd(0x0A, M({U(1), U(3)}));

    const auto begin = [](const Host& host) {
        const Response r = parse(host(cred_mgmt(0x02, {}, token(host, CM))));
        TEST_ASSERT_EQUAL_HEX8(CTAP2_OK, r.status);
        TEST_ASSERT_EQUAL_UINT64(3, r.body.at(U(5)).num);
    };
    begin(ccid);
    TEST_ASSERT_EQUAL_HEX8(CTAP2_OK, ccid(next)[0]);
    TEST_ASSERT_EQUAL_HEX8(CTAP2_ERR_NOT_ALLOWED, hid(next)[0]);
    begin(hid);
    TEST_ASSERT_EQUAL_HEX8(CTAP2_ERR_NOT_ALLOWED, ccid(next)[0]);
    begin(ccid);
    select_fido();
    TEST_ASSERT_EQUAL_HEX8(CTAP2_ERR_NOT_ALLOWED, ccid(next)[0]);
}

static void test_large_blob_write_stays_with_its_session() {
    const Bytes first = cmd(0x0C, M({U(2), B(Bytes(10, 1)), U(3), U(0), U(4), U(40)}));
    const Bytes second = cmd(0x0C, M({U(2), B(Bytes(10, 1)), U(3), U(10)}));
    TEST_ASSERT_EQUAL_HEX8(CTAP2_OK, ccid(first)[0]);
    TEST_ASSERT_EQUAL_HEX8(CTAP1_ERR_INVALID_SEQ, hid(second)[0]);
    TEST_ASSERT_EQUAL_HEX8(CTAP2_OK, ccid(second)[0]);
    select_fido();
    TEST_ASSERT_EQUAL_HEX8(CTAP1_ERR_INVALID_SEQ, ccid(cmd(0x0C, M({U(2), B(Bytes(10, 1)), U(3), U(20)})))[0]);
}

static void test_wrong_pins_count_over_both_transports() {
    g.pin = "1234";
    const auto wrong = [](const Host& host) { return request_token(host, Platform(host), "9999", GA).status; };
    TEST_ASSERT_EQUAL_HEX8(CTAP2_ERR_PIN_INVALID, wrong(hid));
    TEST_ASSERT_EQUAL_HEX8(CTAP2_ERR_PIN_INVALID, wrong(ccid));
    select_fido();
    TEST_ASSERT_EQUAL_HEX8(CTAP2_ERR_PIN_AUTH_BLOCKED, wrong(ccid));
    g.remote_retries = 3;   // the keypad PIN; the mismatch run stays until a power cycle
    scard_reset();
    select_fido();
    TEST_ASSERT_EQUAL_HEX8(CTAP2_ERR_PIN_AUTH_BLOCKED, request_token(ccid, Platform(ccid), "1234", GA).status);
}

static void test_locked_badge_answers_alike() {
    register_user(hid, "example.com", "a", "alice");
    g.locked = true;
    const Bytes silent = cmd(0x02, M({U(1), T("example.com"), U(2), B(kHash), U(5), M({T("up"), Bool(false)})}));
    TEST_ASSERT_EQUAL_HEX8(CTAP2_ERR_NO_CREDENTIALS, hid(silent)[0]);
    TEST_ASSERT_EQUAL_HEX8(CTAP2_ERR_NO_CREDENTIALS, ccid(silent)[0]);
    TEST_ASSERT_EQUAL_HEX8(CTAP2_OK, ccid(get_assertion("example.com"))[0]);    // approved on the badge
}

// --- malformed requests ------------------------------------------------------------------

static std::vector<Bytes> valid_requests() {
    const Bytes tok = token(ccid, MC | GA | CM | LBW | ACFG);
    const Bytes cred = M({T("id"), B(Bytes(64, 0)), T("type"), T("public-key")});
    return {
        make_credential("example.com", user_entity("a", "alice", "Alice"), tok, M({T("minPinLength"), Bool(true)}), 1),
        get_assertion("example.com", tok),
        cred_mgmt(0x07, M({U(2), cred, U(3), user_entity("a", "alice", "Alice")}), tok),
        config(0x03, M({U(1), U(6), U(2), A({T("example.com")}), U(3), Bool(false)}), tok),
        cmd(0x0C, M({U(2), B(Bytes(10, 1)), U(3), U(0), U(4), U(40)})),
        cmd(0x06, M({U(1), U(2), U(2), U(9), U(3), Platform(ccid).cose, U(6), B(Bytes(32, 0)), U(9), U(1)})),
    };
}

static void test_truncated_requests_are_refused_without_effect() {
    g.pin = "1234";
    register_user(ccid, "example.com", "a", "alice");
    const std::vector<Bytes> requests = valid_requests();
    g.prompts = 0;
    const auto nvs = g.nvs;
    const auto records = g.records;
    for (const Bytes& request : requests) {
        for (size_t len = 1; len < request.size(); len++) {
            const Response r = parse(ccid(Bytes(request.begin(), request.begin() + len)));
            TEST_ASSERT_EQUAL_HEX8(CTAP2_ERR_INVALID_CBOR, r.status);
        }
    }
    TEST_ASSERT_EQUAL_INT(0, g.prompts.load());
    TEST_ASSERT_TRUE(nvs == g.nvs && records == g.records);
    TEST_ASSERT_EQUAL_UINT8(3, g.remote_retries);
}

static void test_damaged_requests_and_apdus_do_no_harm() {
    g.pin = "1234";
    g.user = User::Deny;
    std::mt19937 rng(4711);
    const std::vector<Bytes> requests = valid_requests();
    g.remote_retries = 0;   // a damaged clientPIN request is parsed, but compares no PIN
    for (const Bytes& request : requests) {
        for (int i = 0; i < 300; i++) {
            Bytes damaged = request;
            for (uint32_t n = 1 + rng() % 3; n > 0; n--) damaged[1 + rng() % (damaged.size() - 1)] = static_cast<uint8_t>(rng());
            const Bytes out = ccid(damaged);
            TEST_ASSERT_TRUE(!out.empty() && out.size() <= CTAP_MAX_MSG_SIZE);
        }
    }
    // Any byte string as APDU gets a status word, and the applet works afterwards.
    for (int i = 0; i < 3000; i++) {
        Bytes raw(4 + rng() % 12);
        for (uint8_t& b : raw) b = static_cast<uint8_t>(rng());
        raw[0] = std::array<uint8_t, 4>{0x00, 0x80, 0x90, 0x10}[rng() % 4];
        raw[1] = std::array<uint8_t, 7>{0x01, 0x02, 0x03, 0x10, 0x11, 0x12, 0xC0}[rng() % 7];
        apdu(raw);
    }
    select_fido();
    TEST_ASSERT_EQUAL_HEX8(0, ccid(cmd(0x04))[0]);
    TEST_ASSERT_TRUE(g.records.empty());
}

// --- the requests of ykman fido ------------------------------------------------------------

static void test_info_fields_ykman_reads() {
    const Value i = info(ccid);
    TEST_ASSERT_EQUAL_UINT64(2048, i.at(U(0x05)).num);
    TEST_ASSERT_EQUAL_UINT64(4, i.at(U(0x0D)).num);
    TEST_ASSERT_EQUAL_UINT64(8, i.at(U(0x10)).num);
    TEST_ASSERT_EQUAL_UINT64(22, i.at(U(0x14)).num);
    TEST_ASSERT_EQUAL_UINT64(8, i.at(U(0x1D)).num);
    const Value& options = i.at(U(0x04));
    TEST_ASSERT_FALSE(options.at(T("clientPin")).truth());
    TEST_ASSERT_NULL(options.get(T("ep")));
    TEST_ASSERT_NULL(options.get(T("bioEnroll")));
    register_user(ccid, "example.com", "a", "alice");
    TEST_ASSERT_EQUAL_UINT64(21, info(ccid).at(U(0x14)).num);
}

static void test_set_and_change_pin() {
    const Platform p(ccid);
    const auto padded = [&p](const std::string& pin) {
        Bytes b(pin.begin(), pin.end());
        b.resize(64);
        return p.encrypt(b);
    };
    Bytes enc = padded("1234");
    TEST_ASSERT_TRUE(ccid(cmd(0x06, M({U(1), U(2), U(2), U(3), U(3), p.cose, U(4), B(hmac256(p.hmac_key, enc)), U(5), B(enc)}))) ==
                     Bytes({CTAP2_OK}));
    TEST_ASSERT_EQUAL_STRING("1234", g.pin.c_str());
    const auto change = [&](const std::string& from, const std::string& to) {
        const Bytes new_enc = padded(to), hash = p.pin_hash_enc(from);
        return ccid(cmd(0x06, M({U(1), U(2), U(2), U(4), U(3), p.cose, U(4), B(hmac256(p.hmac_key, cat({new_enc, hash}))),
                                 U(5), B(new_enc), U(6), B(hash)})))[0];
    };
    TEST_ASSERT_EQUAL_HEX8(CTAP2_OK, change("1234", "987654"));
    TEST_ASSERT_EQUAL_STRING("987654", g.pin.c_str());
    TEST_ASSERT_EQUAL_HEX8(CTAP2_ERR_PIN_POLICY_VIOLATION, change("987654", "123456789"));
    TEST_ASSERT_EQUAL_STRING("987654", g.pin.c_str());
}

static void test_set_min_pin_length() {
    g.pin = "123456";
    // ykman 5.9.2 without --rp-id: an empty list; ykman 6: no list.
    TEST_ASSERT_EQUAL_HEX8(CTAP2_OK, ccid(config(3, M({U(1), U(5), U(2), A({}), U(3), Bool(false)}), token(ccid, ACFG)))[0]);
    TEST_ASSERT_EQUAL_UINT64(5, info(ccid).at(U(0x0D)).num);
    TEST_ASSERT_EQUAL_HEX8(CTAP2_OK, ccid(config(3, M({U(1), U(6)}), token(ccid, ACFG)))[0]);
    TEST_ASSERT_EQUAL_HEX8(CTAP2_ERR_PIN_POLICY_VIOLATION, ccid(config(3, M({U(1), U(5)}), token(ccid, ACFG)))[0]);

    const auto min_pin = [](const std::string& rp) {
        const Bytes ext = M({T("minPinLength"), Bool(true)});
        const Response r = parse(ccid(make_credential(rp, user_entity("a", "alice"), token(ccid, MC), ext)));
        TEST_ASSERT_EQUAL_HEX8(CTAP2_OK, r.status);
        const Bytes auth = r.body.at(U(2)).bytes;
        const Bytes out = M({T("minPinLength"), U(6)});
        TEST_ASSERT_EQUAL_HEX8(0x41 | 0x04, auth[32] & 0x7F);
        const bool listed = (auth[32] & 0x80) != 0;
        if (listed) TEST_ASSERT_TRUE(std::equal(out.begin(), out.end(), auth.end() - out.size()));
        return listed;
    };
    TEST_ASSERT_FALSE(min_pin("a.example"));
    TEST_ASSERT_EQUAL_HEX8(CTAP2_OK, ccid(config(3, M({U(1), U(6), U(2), A({T("a.example"), T("b.example")})}), token(ccid, ACFG)))[0]);
    TEST_ASSERT_TRUE(min_pin("a.example"));
    TEST_ASSERT_TRUE(min_pin("b.example"));
    TEST_ASSERT_FALSE(min_pin("c.example"));
    // An empty list keeps the list, another one replaces it.
    TEST_ASSERT_EQUAL_HEX8(CTAP2_OK, ccid(config(3, M({U(2), A({})}), token(ccid, ACFG)))[0]);
    TEST_ASSERT_TRUE(min_pin("a.example"));
    TEST_ASSERT_EQUAL_HEX8(CTAP2_OK, ccid(config(3, M({U(2), A({T("c.example")})}), token(ccid, ACFG)))[0]);
    TEST_ASSERT_FALSE(min_pin("a.example"));
    TEST_ASSERT_TRUE(min_pin("c.example"));

    // Eight long RP IDs pass, nine change nothing.
    const auto list = [](int n) {
        Bytes a = head(4, n);
        for (int i = 0; i < n; i++) a = cat({a, T(std::string(200, 'x') + std::to_string(i))});
        return a;
    };
    TEST_ASSERT_EQUAL_HEX8(CTAP2_ERR_KEY_STORE_FULL, ccid(config(3, M({U(1), U(7), U(2), list(9)}), token(ccid, ACFG)))[0]);
    TEST_ASSERT_EQUAL_UINT64(6, info(ccid).at(U(0x0D)).num);
    TEST_ASSERT_EQUAL_HEX8(CTAP2_OK, ccid(config(3, M({U(2), list(8)}), token(ccid, ACFG)))[0]);
    TEST_ASSERT_TRUE(min_pin(std::string(200, 'x') + "7"));
}

static void test_force_pin_change_and_always_uv() {
    g.pin = "1234";
    TEST_ASSERT_EQUAL_HEX8(CTAP2_OK, ccid(config(2, {}, token(ccid, ACFG)))[0]);
    TEST_ASSERT_TRUE(info(ccid).at(U(4)).at(T("alwaysUv")).truth());
    TEST_ASSERT_EQUAL_HEX8(CTAP2_OK, ccid(config(3, M({U(3), Bool(true)}), token(ccid, ACFG)))[0]);
    TEST_ASSERT_TRUE(info(ccid).at(U(0x0C)).truth());
    TEST_ASSERT_EQUAL_HEX8(CTAP2_ERR_PIN_POLICY_VIOLATION, request_token(ccid, Platform(ccid), "1234", ACFG).status);
}

static void test_fingerprints_are_refused() {
    g.pin = "1234";
    TEST_ASSERT_EQUAL_HEX8(CTAP1_ERR_INVALID_COMMAND, ccid(cmd(0x09, M({U(1), U(1)})))[0]);
    TEST_ASSERT_EQUAL_HEX8(CTAP2_ERR_UNAUTHORIZED_PERMISSION, request_token(ccid, Platform(ccid), "1234", BE).status);
    TEST_ASSERT_EQUAL_UINT8(3, g.remote_retries);
}

static void test_credentials_list_update_delete() {
    g.pin = "1234";
    register_user(ccid, "example.com", "a", "alice", "Alice Example");
    Value c = first_credential(ccid, "example.com", token(ccid, CM));
    TEST_ASSERT_EQUAL_STRING("alice", c.at(U(6)).at(T("name")).text().c_str());
    TEST_ASSERT_EQUAL_STRING("Alice Example", c.at(U(6)).at(T("displayName")).text().c_str());
    const Bytes id = c.at(U(7)).at(T("id")).bytes;
    const Bytes cred = M({T("id"), B(id), T("type"), T("public-key")});

    const auto update = [&](const Bytes& user) { return ccid(cred_mgmt(7, M({U(2), cred, U(3), user}), token(ccid, CM)))[0]; };
    const auto names = [&](const std::string& name, const std::string& display) {
        fakes_reload();     // what the record holds, not the cache
        select_fido();
        const Value user = first_credential(ccid, "example.com", token(ccid, CM)).at(U(6));
        TEST_ASSERT_EQUAL_STRING(name.c_str(), user.get(T("name")) ? user.at(T("name")).text().c_str() : "");
        TEST_ASSERT_EQUAL_STRING(display.c_str(), user.get(T("displayName")) ? user.at(T("displayName")).text().c_str() : "");
    };
    const std::string name64(64, 'n'), display64(64, 'd');
    TEST_ASSERT_EQUAL_HEX8(CTAP2_OK, update(user_entity("a", name64, display64)));
    names(name64, display64);
    TEST_ASSERT_EQUAL_HEX8(CTAP2_ERR_KEY_STORE_FULL, update(user_entity("a", name64 + "x", "short")));
    TEST_ASSERT_EQUAL_HEX8(CTAP2_ERR_KEY_STORE_FULL, update(user_entity("a", "short", display64 + "x")));
    TEST_ASSERT_EQUAL_HEX8(CTAP1_ERR_INVALID_PARAMETER, update(user_entity("b", "bob")));
    names(name64, display64);
    TEST_ASSERT_EQUAL_HEX8(CTAP2_OK, update(M({T("id"), B({'a'}), T("displayName"), T("Only")})));
    names("", "Only");
    TEST_ASSERT_EQUAL_HEX8(CTAP2_OK, update(user_entity("a", "bob")));
    names("bob", "");

    TEST_ASSERT_EQUAL_HEX8(CTAP2_OK, ccid(cred_mgmt(6, M({U(2), cred}), token(ccid, CM)))[0]);
    TEST_ASSERT_TRUE(g.records.empty());
    TEST_ASSERT_EQUAL_HEX8(CTAP2_ERR_NO_CREDENTIALS, ccid(cred_mgmt(2, {}, token(ccid, CM)))[0]);
}

static void test_reset() {
    g.pin = "1234";
    register_user(ccid, "example.com", "a", "alice");
    TEST_ASSERT_TRUE(u2f_set_ep_rp_list("corp.example"));
    TEST_ASSERT_EQUAL_HEX8(CTAP2_OK, ccid(config(1, {}, token(ccid, ACFG)))[0]);
    TEST_ASSERT_EQUAL_HEX8(CTAP2_OK, ccid(config(3, M({U(2), A({T("a.example")})}), token(ccid, ACFG)))[0]);
    const Bytes tok = token(ccid, CM);

    const int prompts = g.prompts;
    close_reset_window();
    TEST_ASSERT_TRUE(ccid(cmd(0x07)) == Bytes({CTAP2_ERR_NOT_ALLOWED}));
    TEST_ASSERT_TRUE(hid(cmd(0x07)) == Bytes({CTAP2_ERR_NOT_ALLOWED}));
    TEST_ASSERT_EQUAL_INT(prompts, g.prompts.load());
    plug_in();
    g.user = User::Timeout;
    TEST_ASSERT_TRUE(ccid(cmd(0x07)) == Bytes({CTAP2_ERR_USER_ACTION_TIMEOUT}));
    TEST_ASSERT_TRUE(hid(cmd(0x07)) == Bytes({CTAP2_ERR_USER_ACTION_TIMEOUT}));
    g.user = User::Deny;
    TEST_ASSERT_TRUE(ccid(cmd(0x07)) == Bytes({CTAP2_ERR_OPERATION_DENIED}));
    TEST_ASSERT_EQUAL_size_t(1, g.records.size());

    g.user = User::Approve;
    TEST_ASSERT_TRUE(ccid(cmd(0x07)) == Bytes({CTAP2_OK}));
    TEST_ASSERT_EQUAL_INT(FIDO2_ACTION_RESET, g.prompt_action);
    TEST_ASSERT_TRUE(g.records.empty());
    TEST_ASSERT_EQUAL_size_t(1, g.keys.size());     // the attestation key
    expect_token(ccid, tok, false);
    TEST_ASSERT_FALSE(fido2_storage_min_pin_rp_listed(sha256("a.example").data()));
    TEST_ASSERT_FALSE(info(ccid).at(U(4)).at(T("ep")).truth());     // capable, but off
    TEST_ASSERT_EQUAL_STRING("1234", g.pin.c_str());
}

static void test_card_reinsertion_opens_the_reset_window() {
    close_reset_window();
    fido2_reinsert_card();
    TEST_ASSERT_GREATER_THAN(0, g.card_out_ms);
    g_now_us += g.card_out_ms * 1000LL + 9LL * 1000 * 1000;
    TEST_ASSERT_TRUE(ccid(cmd(0x07)) == Bytes({CTAP2_OK}));
    g_now_us += 1LL * 1000 * 1000;
    TEST_ASSERT_TRUE(ccid(cmd(0x07)) == Bytes({CTAP2_ERR_NOT_ALLOWED}));
}

/// The management applet and the badge menu call fido2_factory_reset() outside the fido2 task.
static void test_factory_reset_from_another_task_ends_every_state() {
    for (const Host& host : {hid, Host(ccid)}) {
        g.pin.clear();
        for (const char* user : {"a", "b"}) register_user(host, "example.com", user, user);
        TEST_ASSERT_EQUAL_HEX8(CTAP2_OK, host(cmd(0x0C, M({U(2), B(Bytes(10, 1)), U(3), U(0), U(4), U(40)})))[0]);
        g.pin = "1234";
        const Platform before(host);
        const Bytes tok = token(host, CM | ACFG);
        TEST_ASSERT_TRUE(fido2_factory_reset());
        expect_token(host, tok, false);
        TEST_ASSERT_EQUAL_HEX8(CTAP1_ERR_INVALID_PARAMETER, request_token(host, before, "1234", CM).status);
        g.pin.clear();
        TEST_ASSERT_EQUAL_HEX8(CTAP1_ERR_INVALID_SEQ, host(cmd(0x0C, M({U(2), B(Bytes(10, 1)), U(3), U(10)})))[0]);

        for (const char* user : {"a", "b"}) register_user(host, "example.com", user, user);
        TEST_ASSERT_EQUAL_UINT64(2, parse(host(get_assertion("example.com"))).body.at(U(5)).num);
        TEST_ASSERT_TRUE(fido2_factory_reset());
        TEST_ASSERT_EQUAL_HEX8(CTAP2_ERR_NOT_ALLOWED, host(cmd(0x08))[0]);

        for (const char* rp : {"a.example", "b.example"}) register_user(host, rp, "a", "a");
        g.pin = "1234";
        TEST_ASSERT_EQUAL_UINT64(2, parse(host(cred_mgmt(0x02, {}, token(host, CM)))).body.at(U(5)).num);
        TEST_ASSERT_TRUE(fido2_factory_reset());
        TEST_ASSERT_EQUAL_HEX8(CTAP2_ERR_NOT_ALLOWED, host(cmd(0x0A, M({U(1), U(3)})))[0]);
        TEST_ASSERT_TRUE(g.records.empty());
    }

    // A registration that waits for the user ends without a credential.
    g.pin.clear();
    const int prompts = g.prompts;
    g.user = User::Wait;
    TEST_ASSERT_EQUAL_HEX16(0x9100, send_blocks(make_credential("example.com", user_entity("a", "a"), {})).sw);
    wait_for_prompt(prompts + 1);
    TEST_ASSERT_TRUE(fido2_factory_reset());
    TEST_ASSERT_TRUE(finish(apdu({0x80, 0x11, 0x00, 0x00})) == Bytes({CTAP2_ERR_KEEPALIVE_CANCEL}));
    TEST_ASSERT_TRUE(g.records.empty());
    g.user = User::Approve;
    register_user(ccid, "example.com", "a", "a");
}

// --- enterprise attestation --------------------------------------------------------------------

/// Every registration answers byte for byte as firmware 0.9.4 does, over both transports.
static void test_registrations_attest_as_0_9_4() {
    static const char* const kExpected[] = {
#include "attestation_0_9_4.inc"
    };
    const auto u2f_hid = [](const Bytes& request) {
        Bytes out(CTAP_MAX_MSG_SIZE);
        uint16_t len = 0;
        on_task([&] {
            ctap2_begin_request(&kHid, CTAP_SESSION_HID, 1);
            len = u2f_process_apdu(request.data(), static_cast<uint16_t>(request.size()), out.data(), CTAP_MAX_MSG_SIZE);
        });
        out.resize(len);
        return out;
    };
    const auto u2f_ccid = [](const Bytes& request) { return cat({finish(apdu(request)), {0x90, 0x00}}); };
    const auto check = [](const std::array<Bytes, 4>& responses) {
        for (size_t i = 0; i < responses.size(); i++) {
            std::string hex;
            for (const uint8_t b : responses[i]) {
                char digits[3];
                snprintf(digits, sizeof(digits), "%02x", b);
                hex += digits;
            }
            TEST_ASSERT_EQUAL_STRING(kExpected[i], hex.c_str());
        }
    };
    check(attestation_scenario(hid, u2f_hid));
    fakes_boot();
    select_fido();
    check(attestation_scenario(ccid, u2f_ccid));
    TEST_ASSERT_TRUE(u2f_clear_attestation_cert());
}

static void test_enterprise_attestation_is_off_by_default() {
    g.pin = "1234";
    const auto plain = [](uint64_t ep) {
        return ccid(make_credential("corp.example", user_entity("a", "alice"), token(ccid, MC), {}, ep));
    };
    // Not capable: no list.
    TEST_ASSERT_EQUAL_HEX8(CTAP2_ERR_UNSUPPORTED_OPTION, ccid(config(1, {}, token(ccid, ACFG)))[0]);
    TEST_ASSERT_TRUE(plain(1) == Bytes({CTAP1_ERR_INVALID_PARAMETER}));
    // Capable, off.
    TEST_ASSERT_TRUE(u2f_set_ep_rp_list("corp.example"));
    TEST_ASSERT_FALSE(info(ccid).at(U(4)).at(T("ep")).truth());
    TEST_ASSERT_TRUE(plain(1) == Bytes({CTAP1_ERR_INVALID_PARAMETER}));
    TEST_ASSERT_EQUAL_INT(0, g.prompts.load());

    const Response r = parse(plain(0));
    TEST_ASSERT_EQUAL_HEX8(CTAP2_OK, r.status);
    TEST_ASSERT_NULL(r.body.get(U(4)));
    TEST_ASSERT_FALSE(g.prompt_identifies);
}

static void test_enterprise_attestation_for_listed_rps_only() {
    g.pin = "1234";
    TEST_ASSERT_TRUE(u2f_set_ep_rp_list("corp.example login.corp.example"));
    TEST_ASSERT_EQUAL_HEX8(CTAP2_OK, ccid(config(1, {}, token(ccid, ACFG)))[0]);
    TEST_ASSERT_EQUAL_HEX8(CTAP2_OK, ccid(config(1, {}, token(ccid, ACFG)))[0]);
    TEST_ASSERT_TRUE(info(ccid).at(U(4)).at(T("ep")).truth());

    const auto attested = [](const std::string& rp, uint64_t ep) {
        const Response r = parse(ccid(make_credential(rp, user_entity("a", "alice"), token(ccid, MC), {}, ep)));
        TEST_ASSERT_EQUAL_HEX8(CTAP2_OK, r.status);
        const bool enterprise = r.body.get(U(4)) && r.body.at(U(4)).truth();
        TEST_ASSERT_EQUAL(enterprise, g.prompt_identifies);
        return enterprise;
    };
    TEST_ASSERT_TRUE(attested("corp.example", 1));
    TEST_ASSERT_TRUE(attested("login.corp.example", 2));
    TEST_ASSERT_FALSE(attested("corp.example", 0));
    TEST_ASSERT_FALSE(attested("example", 1));
    TEST_ASSERT_FALSE(attested("evil-corp.example", 2));
    TEST_ASSERT_EQUAL_HEX8(CTAP2_ERR_INVALID_OPTION,
                           ccid(make_credential("corp.example", user_entity("a", "a"), token(ccid, MC), {}, 3))[0]);

    // Another list switches it off, no list withdraws it.
    TEST_ASSERT_TRUE(u2f_set_ep_rp_list("other.example"));
    TEST_ASSERT_FALSE(info(ccid).at(U(4)).at(T("ep")).truth());
    TEST_ASSERT_TRUE(u2f_set_ep_rp_list(""));
    TEST_ASSERT_NULL(info(ccid).at(U(4)).get(T("ep")));
}

// --- U2F ------------------------------------------------------------------------------------------

static void test_u2f_over_ccid() {
    const Reply version = apdu({0x00, 0x03, 0x00, 0x00});
    TEST_ASSERT_EQUAL_HEX16(0x9000, version.sw);
    TEST_ASSERT_TRUE(version.data == Bytes({'U', '2', 'F', '_', 'V', '2'}));

    const Bytes app = sha256("https://u2f.example"), challenge(32, 0x33);
    const Bytes reg = finish(apdu(short_apdu(0x00, 0x01, 0x03, 0x00, cat({challenge, app}))));
    const Bytes handle(reg.begin() + 67, reg.begin() + 67 + 64);
    const Bytes auth = cat({challenge, app, {64}, handle});
    TEST_ASSERT_EQUAL_HEX16(0x6985, apdu(short_apdu(0x00, 0x02, 0x07, 0x00, auth)).sw);
    const Reply signed_ = apdu(short_apdu(0x00, 0x02, 0x03, 0x00, auth));
    TEST_ASSERT_EQUAL_HEX16(0x9000, signed_.sw);
    TEST_ASSERT_TRUE(Bytes(signed_.data.begin(), signed_.data.begin() + 5) == Bytes({1, 0, 0, 0, 1}));
    g.user = User::Deny;
    TEST_ASSERT_EQUAL_HEX16(0x6985, apdu(short_apdu(0x00, 0x02, 0x03, 0x00, auth)).sw);
    TEST_ASSERT_EQUAL_HEX16(0x6700, apdu(short_apdu(0x00, 0x01, 0x03, 0x00, Bytes(63, 0))).sw);
    TEST_ASSERT_TRUE(fido2_storage_set_always_uv(true));
    TEST_ASSERT_EQUAL_HEX16(0x6986, apdu(short_apdu(0x00, 0x02, 0x03, 0x00, auth)).sw);
}

// --- records of firmware 0.9.4 ------------------------------------------------------------------------

static constexpr size_t kOldRecordSize = 323;

/// A discoverable P-256 credential record as 0.9.4 writes it.
static Bytes old_record() {
    Bytes r;
    const auto put = [&r](const void* p, size_t len, size_t field) {
        const size_t start = r.size();
        r.insert(r.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + len);
        r.resize(start + field);
    };
    const Bytes hash = sha256("example.com");
    const uint8_t counter[] = {41, 0, 0, 0}, tail[] = {0x01, 2, CDC_CURVE_P256}, user_id_len = 3;
    put("FID2", 4, 4);
    put(hash.data(), 32, 32);
    put("example.com", 11, 64);
    put("uid", 3, 64);
    put(&user_id_len, 1, 1);
    put("thirty-one bytes of user name..", 31, 32);
    put(counter, 4, 4);
    put(Bytes(16, 0xA1).data(), 16, 16);        // credential ID nonce
    put(tail, 3, 3);                            // flags, credProtect, curve
    put("", 0, 7);                              // reserved
    put(Bytes(32, 0xB2).data(), 32, 32);        // largeBlobKey
    put(Bytes(32, 0xC3).data(), 32, 32);        // CredRandomWithUV
    put(Bytes(32, 0xD4).data(), 32, 32);        // CredRandomWithoutUV
    TEST_ASSERT_EQUAL_size_t(kOldRecordSize, r.size());
    return r;
}

static void test_records_of_0_9_4_stay_readable_and_unchanged() {
    const uint8_t slot = 5;
    const Bytes old = old_record();
    g.pin = "1234";
    g.records[kRmemStart + slot] = old;
    cdc::hal::getSecureElementInstance()->eccGenerate(kEccStart + slot, cdc::hal::EccCurve::P256);
    fakes_reload();
    TEST_ASSERT_TRUE(old == g.records[kRmemStart + slot]);

    fido2_credential_info_t cred;
    TEST_ASSERT_TRUE(fido2_storage_get_credential(slot, &cred));
    TEST_ASSERT_EQUAL_STRING("example.com", cred.rp_id);
    TEST_ASSERT_EQUAL_STRING("thirty-one bytes of user name..", cred.user_name);
    TEST_ASSERT_EQUAL_STRING("", cred.display_name);
    TEST_ASSERT_EQUAL_UINT32(41, cred.sign_count);
    TEST_ASSERT_EQUAL_UINT8(2, cred.cred_protect);
    TEST_ASSERT_TRUE(cred.resident_key);

    // An assertion changes only the counter.
    TEST_ASSERT_EQUAL_HEX8(CTAP2_OK, ccid(get_assertion("example.com", token(ccid, GA)))[0]);
    Bytes expected = old;
    expected[4 + 32 + 64 + 64 + 1 + 32] = 42;
    TEST_ASSERT_TRUE(expected == g.records[kRmemStart + slot]);

    // A displayName moves it to the long form and keeps everything else.
    const auto id = [slot] {
        Bytes b(64, 0);
        b[0] = slot;
        std::fill(b.begin() + 1, b.begin() + 17, 0xA1);
        return M({T("id"), B(b), T("type"), T("public-key")});
    }();
    const auto update = [&id](const Bytes& user) {
        TEST_ASSERT_EQUAL_HEX8(CTAP2_OK, ccid(cred_mgmt(7, M({U(2), id, U(3), user}), token(ccid, CM)))[0]);
    };
    update(user_entity("uid", "thirty-one bytes of user name..", "Display"));
    TEST_ASSERT_GREATER_THAN(kOldRecordSize, g.records[kRmemStart + slot].size());
    update(user_entity("uid", "thirty-one bytes of user name.."));
    TEST_ASSERT_TRUE(expected == g.records[kRmemStart + slot]);
}

static void test_corrupt_records_block_their_slot() {
    const Bytes old = old_record();
    std::vector<Bytes> bad = {Bytes(old.begin(), old.end() - 1), cat({old, {0}}), cat({old, Bytes(94, 0)}), cat({old, Bytes(95, 0)})};
    for (const auto& [name_len, display_len] : {std::pair<uint8_t, uint8_t>{65, 1}, {1, 65}, {255, 255}}) {
        Bytes r = cat({old, Bytes(94, 'x')});
        r[kOldRecordSize - 96 - 7] = name_len;
        r[kOldRecordSize - 96 - 6] = display_len;
        bad.push_back(r);
    }
    for (const Bytes& record : bad) {
        g.records.clear();
        g.records[kRmemStart] = record;
        fakes_reload();
        TEST_ASSERT_FALSE(fido2_storage_slot_used(0));
        TEST_ASSERT_EQUAL_UINT8(21, fido2_storage_free_count());
        TEST_ASSERT_TRUE(record == g.records[kRmemStart]);
    }
}

int main() {
    scard_register_applet(fido_applet(), false);
    UNITY_BEGIN();
    RUN_TEST(test_select_names_the_version);
    RUN_TEST(test_unknown_instructions_and_parameters);
    RUN_TEST(test_control_end_closes_the_session);
    RUN_TEST(test_get_info_is_the_same_on_both_transports_and_in_every_framing);
    RUN_TEST(test_chain_is_dropped_by_other_commands_and_limited);
    RUN_TEST(test_pending_request_reports_status_until_the_touch);
    RUN_TEST(test_cancel_ends_the_pending_request);
    RUN_TEST(test_new_command_replaces_the_pending_request);
    RUN_TEST(test_host_without_polling_gets_the_answer_in_one_command);
    RUN_TEST(test_blocking_command_yields_to_the_main_task);
    RUN_TEST(test_ended_session_cancels_its_prompt_and_keeps_its_response);
    RUN_TEST(test_token_serves_only_its_session);
    RUN_TEST(test_token_ends_with_lock_pin_change_and_time);
    RUN_TEST(test_get_next_assertion_stays_with_its_session);
    RUN_TEST(test_enumeration_stays_with_its_session);
    RUN_TEST(test_large_blob_write_stays_with_its_session);
    RUN_TEST(test_locked_badge_answers_alike);
    RUN_TEST(test_truncated_requests_are_refused_without_effect);
    RUN_TEST(test_damaged_requests_and_apdus_do_no_harm);
    RUN_TEST(test_info_fields_ykman_reads);
    RUN_TEST(test_set_and_change_pin);
    RUN_TEST(test_set_min_pin_length);
    RUN_TEST(test_force_pin_change_and_always_uv);
    RUN_TEST(test_fingerprints_are_refused);
    RUN_TEST(test_credentials_list_update_delete);
    RUN_TEST(test_reset);
    RUN_TEST(test_card_reinsertion_opens_the_reset_window);
    RUN_TEST(test_factory_reset_from_another_task_ends_every_state);
    RUN_TEST(test_registrations_attest_as_0_9_4);
    RUN_TEST(test_enterprise_attestation_is_off_by_default);
    RUN_TEST(test_enterprise_attestation_for_listed_rps_only);
    RUN_TEST(test_u2f_over_ccid);
    RUN_TEST(test_records_of_0_9_4_stay_readable_and_unchanged);
    RUN_TEST(test_corrupt_records_block_their_slot);
    // Last: the block after three mismatches lasts until a restart.
    RUN_TEST(test_wrong_pins_count_over_both_transports);
    const int failures = UNITY_END();
    // The fido2 task thread still waits; leave without destroying what it uses.
    fflush(stdout);
    _Exit(failures);
}
