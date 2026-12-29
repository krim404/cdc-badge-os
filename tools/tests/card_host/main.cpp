// The smart card side of the badge as a host program for
// tools/tests/test_secure_channel.py: the real dispatcher, secure channel,
// Security Domain, YubiHSM Auth, OATH and OTP applets with the real crypto, stores in
// memory and an applet that echoes. Reads one line per request:
//   <hex>    command APDU, answered with the response APDU in hex
//   reset    card reset
//   lock     the badge gets locked
//   unlock   the badge is unlocked
//   yes, no  how the user answers from now on
//   prompts  answers the number of prompts so far
// Every other request is answered with "ok".

#include "../../../components/cdc_scard/src/apdu.cpp"
#include "../../../components/cdc_scard/src/scard.cpp"
#include "../../../test/host/fakes/KeyStoreFake.h"
#include "../../../test/host/fakes/RandomElement.h"
#include "HsmAuthApplet.h"
#include "OathApplet.h"
#include "OtpApplet.h"
#include "cdc_core/Crypto.h"
#include "cdc_scard/resp_chain.h"
#include "cdc_scard/security_domain.h"

#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>

static bool g_locked = false;
static uint32_t g_locks = 0;
static bool g_userConfirms = true;
static int g_prompts = 0;

extern "C" {
void log_write(log_level_t, const char*, const char*, ...) {}
bool usb_applets_locked(void) { return g_locked; }
uint32_t usb_applets_lock_count(void) { return g_locks; }
void feedback_report(feedback_service_t, feedback_op_t, feedback_result_t) {}
void feedback_report_verify(feedback_service_t, bool, int) {}
void feedback_report_session(feedback_service_t, feedback_op_t, feedback_result_t) {}
void randombytes_buf(void* const, const size_t) { std::abort(); }
void sodium_misuse(void) { std::abort(); }
}
void esp_fill_random(void* buf, size_t len) {
    for (size_t i = 0; i < len; ++i) static_cast<unsigned char*>(buf)[i] = static_cast<unsigned char>(std::rand());
}
extern "C" bool scard_mgmt_serial(uint8_t* out) {
    memcpy(out, "\x01\x12\x34\x56", 4);
    return true;
}
namespace cdc::core {
void mainWatchdogPause() {}
void mainWatchdogResume() {}
}  // namespace cdc::core

static bool answer() {
    ++g_prompts;
    return g_userConfirms;
}

// Echo applet: INS 01 answers the command data.
static uint8_t g_echo[4096];
static resp_chain_t g_out = {g_echo, 0, 0};
static int echo(const uint8_t* cmd, size_t len, uint8_t* resp, size_t max) {
    apdu_t a;
    if (!apdu_parse(cmd, len, &a) || a.lc > sizeof(g_echo)) return static_cast<int>(apdu_sw(resp, 0x6700));
    if (a.ins == INS_GET_RESPONSE) return resp_chain_get_response(&g_out, &a, resp, max);
    if (a.ins == INS_SELECT) return static_cast<int>(apdu_sw(resp, 0x9000));
    if (a.ins != 0x01) return static_cast<int>(apdu_sw(resp, 0x6D00));
    if (a.lc > 0) memcpy(g_echo, a.data, a.lc);
    return resp_chain_emit(&g_out, a.lc, a.le, resp, max);
}

// OATH accounts in memory; HMAC-SHA1 only.
namespace oath {
struct Account {
    oath_meta_t meta;
    std::vector<uint8_t> key;
};
static Account g_accounts[OATH_MAX_CREDENTIALS];
static std::vector<uint8_t> g_accessKey;

static bool hmac(const uint8_t* key, size_t keyLen, const uint8_t* data, size_t len, uint8_t out[20]) {
    return cdc::crypto::hmac(cdc::crypto::Hash::Sha1, key, keyLen, data, len, out);
}
static oath_put_t put(uint8_t type, const char* name, const char* issuer, const uint8_t* key, uint8_t keyLen,
                      uint8_t digits, uint32_t period, uint8_t algorithm, uint64_t, uint8_t flags) {
    for (Account& a : g_accounts) {
        if (a.meta.used) continue;
        a.meta = {true, {}, {}, type, algorithm, digits, period, flags};
        snprintf(a.meta.name, sizeof(a.meta.name), "%s", name);
        snprintf(a.meta.issuer, sizeof(a.meta.issuer), "%s", issuer);
        a.key.assign(key, key + keyLen);
        return OATH_PUT_OK;
    }
    return OATH_PUT_NO_SPACE;
}
static const oath_backend_t kBackend = {
    [] { return static_cast<uint16_t>(OATH_MAX_CREDENTIALS); },
    [](uint16_t slot, oath_meta_t* out) { return (*out = g_accounts[slot].meta).used; },
    [](uint16_t slot, const uint8_t* challenge, uint8_t* out, size_t* len, uint8_t* digits) {
        *len = 20;
        *digits = g_accounts[slot].meta.digits;
        return hmac(g_accounts[slot].key.data(), g_accounts[slot].key.size(), challenge, 8, out);
    },
    [](uint8_t, const char*, const char*, uint8_t, uint32_t, uint8_t algorithm) { return algorithm == 0; },
    put,
    [](uint16_t slot, const char* name, const char* issuer, uint32_t) {
        snprintf(g_accounts[slot].meta.name, sizeof(g_accounts[slot].meta.name), "%s", name);
        snprintf(g_accounts[slot].meta.issuer, sizeof(g_accounts[slot].meta.issuer), "%s", issuer);
        return true;
    },
    [](uint16_t slot) { g_accounts[slot] = {}; return true; },
    [] { for (Account& a : g_accounts) a = {}; return true; },
    [](uint8_t* out) { memset(out, 0xD1, 8); },
    [](uint8_t* out) {
        if (g_accessKey.empty()) return OATH_AKEY_NONE;
        memcpy(out, g_accessKey.data(), g_accessKey.size());
        return OATH_AKEY_SET;
    },
    [](const uint8_t* key) { g_accessKey.assign(key, key + 16); return true; },
    [] { g_accessKey.clear(); },
    hmac,
    [](uint8_t* out, size_t len) { return s_element.getRandomStrict(out, static_cast<uint16_t>(len)); },
    [](oath_confirm_t, const char*, const char*) { return answer(); },
};
}  // namespace oath

int main() {
    static const uint8_t kEchoAid[] = {0xF0, 0x01, 0x02, 0x03, 0x04, 0x05};
    static const scard_applet_t kEcho = {"echo", kEchoAid, sizeof(kEchoAid), echo, nullptr, nullptr, FEEDBACK_SVC_USB, 0};
    scard_sd_init([](scard_sd_confirm_t) { return answer() && !g_locked; });
    scard_register_applet(&kEcho, false);
    scard_register_applet(scard_sd_applet(), false);
    scard_register_applet(cdc::mod_hsmauth::applet([](cdc::mod_hsmauth::Confirm, const char*) { return answer(); }), false);

    oath_set_backend(&oath::kBackend);
    scard_register_applet(oath_applet(), false);
    scard_register_applet(cdc::mod_2fa::otp_applet([](cdc::mod_2fa::OtpConfirm, uint8_t) { return answer(); }), false);

    std::string line;
    static uint8_t resp[2050];
    while (std::getline(std::cin, line)) {
        std::string out = "ok";
        if (line == "reset") {
            scard_reset();
        } else if (line == "lock") {
            g_locked = true;
            ++g_locks;
        } else if (line == "unlock") {
            g_locked = false;
        } else if (line == "yes" || line == "no") {
            g_userConfirms = line == "yes";
        } else if (line == "prompts") {
            out = std::to_string(g_prompts);
        } else {
            std::vector<uint8_t> cmd;
            for (size_t i = 0; i + 1 < line.size(); i += 2) {
                cmd.push_back(static_cast<uint8_t>(std::stoi(line.substr(i, 2), nullptr, 16)));
            }
            const int n = scard_dispatch_apdu(cmd.data(), cmd.size(), resp, sizeof(resp));
            out.clear();
            char hex[3];
            for (int i = 0; i < n; ++i) {
                snprintf(hex, sizeof(hex), "%02x", resp[i]);
                out += hex;
            }
        }
        std::cout << out << std::endl;
    }
    return 0;
}
