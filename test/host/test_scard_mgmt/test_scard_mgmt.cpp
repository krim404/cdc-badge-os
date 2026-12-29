// Host unit tests for the Yubico management applet (cdc_scard/mgmt.cpp)
// behind the applet dispatcher:
//   - SELECT answers the shared Yubico version as text, as yubikit parses it
//   - GET DEVICE INFO encodes the TLVs of mgmt.h; enabled capabilities follow
//     the registered CCID applets and the HID capability mask
//   - the serial TLV is the last four MAC bytes and absent without a MAC
//   - WRITE CONFIG and SET MODE as yubikit sends them switch applications
//     after a confirmation, survive a reboot and are refused while locked
//   - a switched-off applet is not selectable and gets no APDU
//   - the lock code guards every write and blocks after three wrong codes
//   - DEVICE RESET resets every registered application or answers an error
//   - settings the badge has no use for are refused, never ignored
//   - the Yubico OTP AID is not taken by the management applet
// Run with: pio test -e native

#include <unity.h>

#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "../../../components/cdc_scard/src/apdu.cpp"
#include "../../../components/cdc_scard/src/scard.cpp"
#include "../fakes/NoSecureChannel.h"
#define TAG MGMT_TAG  // scard.cpp has its own
#include "../../../components/cdc_scard/src/mgmt.cpp"
#undef TAG
#include "../fakes/CryptoFake.h"

extern "C" void log_write(log_level_t, const char*, const char*, ...) {}
namespace cdc::core {
void mainWatchdogPause() {}
void mainWatchdogResume() {}
}  // namespace cdc::core
static bool g_locked = false;
static uint32_t g_lock_count = 0;
extern "C" bool usb_applets_locked(void) { return g_locked; }
extern "C" uint32_t usb_applets_lock_count(void) { return g_lock_count; }
extern "C" void feedback_report(feedback_service_t, feedback_op_t, feedback_result_t) {}

static const uint8_t kMac[6] = {0x24, 0x58, 0x7C, 0x12, 0x34, 0x56};
static bool g_mac_ok = true;
extern "C" esp_err_t esp_efuse_mac_get_default(uint8_t* mac) {
    if (!g_mac_ok) return ESP_FAIL;
    memcpy(mac, kMac, sizeof(kMac));
    return ESP_OK;
}

// NVS model of the one namespace the applet uses.
static std::map<std::string, uint16_t> g_nvs;
static esp_err_t g_nvs_error = ESP_OK;
esp_err_t nvs_open(const char*, nvs_open_mode_t, nvs_handle_t* handle) {
    *handle = 1;
    return g_nvs_error;
}
void nvs_close(nvs_handle_t) {}
esp_err_t nvs_commit(nvs_handle_t) { return ESP_OK; }
esp_err_t nvs_get_u16(nvs_handle_t, const char* key, uint16_t* value) {
    const auto it = g_nvs.find(key);
    if (it == g_nvs.end()) return ESP_ERR_NVS_NOT_FOUND;
    *value = it->second;
    return ESP_OK;
}
esp_err_t nvs_get_u8(nvs_handle_t handle, const char* key, uint8_t* value) {
    uint16_t v = 0;
    const esp_err_t err = nvs_get_u16(handle, key, &v);
    if (err == ESP_OK) *value = (uint8_t)v;
    return err;
}
esp_err_t nvs_set_u16(nvs_handle_t, const char* key, uint16_t value) {
    g_nvs[key] = value;
    return ESP_OK;
}
esp_err_t nvs_set_u8(nvs_handle_t handle, const char* key, uint8_t value) { return nvs_set_u16(handle, key, value); }

// Key store model: the lock-code record.
using cdc::core::KeyStore;
static std::vector<uint8_t> g_lock_record;
static KeyStore::Result g_store_result = KeyStore::Result::OK;
KeyStore& KeyStore::instance() {
    static KeyStore store;
    return store;
}
KeyStore::Result KeyStore::put(const char*, const char*, uint8_t, const uint8_t*, size_t, const uint8_t* secret,
                               size_t len) {
    if (g_store_result == Result::OK) g_lock_record.assign(secret, secret + len);
    return g_store_result;
}
KeyStore::Result KeyStore::get(const char*, const char*, uint8_t*, uint8_t*, size_t* pub_len, uint8_t* secret,
                               size_t* len) {
    if (g_store_result != Result::OK) return g_store_result;
    if (g_lock_record.empty()) return Result::NOT_FOUND;
    memcpy(secret, g_lock_record.data(), g_lock_record.size());
    *pub_len = 0;
    *len = g_lock_record.size();
    return Result::OK;
}
KeyStore::Result KeyStore::erase(const char*, const char*) {
    g_lock_record.clear();
    return Result::OK;
}

// The badge side: a user who confirms or declines, and the queued work.
static bool g_user_confirms = true;
static int g_prompts = 0;
static scard_mgmt_change_t g_change = {};
static int g_applied = 0;
static uint16_t g_applied_on = 0;
static uint16_t g_applied_off = 0;
static bool g_reenumerate = false;
static const scard_mgmt_host_t kHost = {
    [](const scard_mgmt_change_t* change) {
        g_prompts++;
        g_change = *change;
        return g_user_confirms;
    },
    [](uint16_t on, uint16_t off, bool reenumerate) {
        g_applied++;
        g_applied_on = on;
        g_applied_off = off;
        g_reenumerate = reenumerate;
    },
};

// The applications of the badge. Their data is a flag each; a reset may fail.
enum { APP_PIV, APP_OATH, APP_OPENPGP, APP_FIDO, APP_COUNT };
static bool g_has_data[APP_COUNT];
static bool g_reset_fails[APP_COUNT];
static int g_resets = 0;
template <int App>
static bool reset_app(void) {
    g_resets++;
    if (g_reset_fails[App]) return false;
    g_has_data[App] = false;
    return true;
}
static const scard_mgmt_app_t kApps[APP_COUNT] = {
    {"piv", "PIV", "mod_piv", SCARD_MGMT_CAP_PIV, reset_app<APP_PIV>},
    {"oath", "OATH", "mod_2fa", SCARD_MGMT_CAP_OATH, reset_app<APP_OATH>},
    {"openpgp", "OpenPGP", "mod_gpg", SCARD_MGMT_CAP_OPENPGP, reset_app<APP_OPENPGP>},
    {nullptr, "FIDO2, U2F", "mod_fido2", SCARD_MGMT_CAP_FIDO2 | SCARD_MGMT_CAP_U2F, reset_app<APP_FIDO>},
};

// The applet of the FIDO application, reset with it.
static const scard_mgmt_app_t kFidoCardApp = {"fido", "FIDO smart card", "mod_fido2", SCARD_MGMT_CAP_FIDO_CCID, nullptr};

// Stub CCID applets standing in for the modules' registrations.
static int stub_process(const uint8_t*, size_t, uint8_t* resp, size_t) {
    resp[0] = 0x90;
    resp[1] = 0x00;
    return 2;
}
static const uint8_t kPivAid[] = {0xA0, 0x00, 0x00, 0x03, 0x08};
static const uint8_t kOathAid[] = {0xA0, 0x00, 0x00, 0x05, 0x27, 0x21, 0x01};
static const scard_applet_t kPiv = {"piv", kPivAid, sizeof(kPivAid), stub_process, nullptr, nullptr};
static const uint8_t kFidoAid[] = {0xA0, 0x00, 0x00, 0x06, 0x47, 0x2F, 0x00, 0x01};
static const scard_applet_t kFidoCard = {"fido", kFidoAid, sizeof(kFidoAid), stub_process, nullptr, nullptr};
static const scard_applet_t kOath = {"oath", kOathAid, sizeof(kOathAid), stub_process, nullptr, nullptr};

static const uint8_t kSelectMgmt[] = {0x00, 0xA4, 0x04, 0x00, 0x08,
                                      0xA0, 0x00, 0x00, 0x05, 0x27, 0x47, 0x11, 0x17};

static std::vector<uint8_t> transmit(const std::vector<uint8_t>& cmd) {
    uint8_t resp[300];
    const int n = scard_dispatch_apdu(cmd.data(), cmd.size(), resp, sizeof(resp));
    TEST_ASSERT_GREATER_OR_EQUAL(2, n);
    return std::vector<uint8_t>(resp, resp + n);
}

static uint16_t sw_of(const std::vector<uint8_t>& r) {
    return (uint16_t)(r[r.size() - 2] << 8 | r[r.size() - 1]);
}

static void select_mgmt(void) {
    const std::vector<uint8_t> r =
        transmit(std::vector<uint8_t>(kSelectMgmt, kSelectMgmt + sizeof(kSelectMgmt)));
    TEST_ASSERT_EQUAL_HEX16(0x9000, sw_of(r));
}

void setUp(void) {
    g_mac_ok = true;
    g_locked = false;
    g_nvs.clear();
    g_nvs_error = ESP_OK;
    g_lock_record.clear();
    g_store_result = KeyStore::Result::OK;
    g_user_confirms = true;
    g_prompts = g_applied = g_resets = 0;
    g_change = {};
    g_lock_count++;
    scard_mgmt_init(&kHost);
    for (int i = 0; i < APP_COUNT; i++) {
        TEST_ASSERT_TRUE(scard_mgmt_register_app(&kApps[i]));
        g_has_data[i] = true;
        g_reset_fails[i] = false;
    }
    TEST_ASSERT_TRUE(scard_mgmt_register_app(&kFidoCardApp));
    scard_mgmt_set_usb_enabled(0xFFFF, false);
    TEST_ASSERT_TRUE(scard_register_applet(scard_mgmt_applet(), false));
}

void tearDown(void) {
    scard_unregister_applet("mgmt");
    scard_unregister_applet("piv");
    scard_unregister_applet("oath");
    scard_unregister_applet("fido");
}

void test_reader_capabilities_and_name(void) {
    const auto info = [] {
        std::map<uint8_t, std::vector<uint8_t>> tlvs;
        const std::vector<uint8_t> r = transmit({0x00, 0x1D, 0x00, 0x00, 0x00});
        for (size_t pos = 1; pos + 2 < r.size(); pos += 2u + r[pos + 1]) {
            tlvs[r[pos]].assign(r.begin() + pos + 2, r.begin() + pos + 2 + r[pos + 1]);
        }
        return tlvs;
    };
    select_mgmt();
    auto tlvs = info();
    // PIV, OATH, OpenPGP, FIDO2 and U2F, without the USB-only bit 1000.
    TEST_ASSERT_TRUE((tlvs[0x0D] == std::vector<uint8_t>{0x02, 0x3A}));
    TEST_ASSERT_TRUE((tlvs[0x0E] == std::vector<uint8_t>{0x00, 0x00}));
    TEST_ASSERT_EQUAL_STRING("CDC Badge", std::string(tlvs[0x1B].begin(), tlvs[0x1B].end()).c_str());

    TEST_ASSERT_TRUE(scard_register_applet(&kPiv, false));
    // FIDO over HID alone is out of reach for a card reader.
    scard_mgmt_set_usb_enabled(SCARD_MGMT_CAP_FIDO2 | SCARD_MGMT_CAP_U2F, true);
    TEST_ASSERT_TRUE((info()[0x0E] == std::vector<uint8_t>{0x00, 0x10}));
    TEST_ASSERT_TRUE(scard_register_applet(&kFidoCard, false));
    TEST_ASSERT_TRUE((info()[0x0E] == std::vector<uint8_t>{0x02, 0x12}));
}

void test_select_answers_version_text(void) {
    const std::vector<uint8_t> r =
        transmit(std::vector<uint8_t>(kSelectMgmt, kSelectMgmt + sizeof(kSelectMgmt)));
    const std::string version = std::to_string(SCARD_YK_VERSION_MAJOR) + "." +
                                std::to_string(SCARD_YK_VERSION_MINOR) + "." +
                                std::to_string(SCARD_YK_VERSION_PATCH);
    std::vector<uint8_t> expected(version.begin(), version.end());
    expected.insert(expected.end(), {0x90, 0x00});
    TEST_ASSERT_EQUAL_UINT(expected.size(), r.size());
    TEST_ASSERT_EQUAL_HEX8_ARRAY(expected.data(), r.data(), expected.size());
}

void test_device_info_encoding(void) {
    TEST_ASSERT_TRUE(scard_register_applet(&kPiv, false));
    TEST_ASSERT_TRUE(scard_register_applet(&kOath, false));
    scard_mgmt_set_usb_enabled(SCARD_MGMT_CAP_FIDO2 | SCARD_MGMT_CAP_U2F, true);
    select_mgmt();
    const std::vector<uint8_t> r = transmit({0x00, 0x1D, 0x00, 0x00});
    const std::vector<uint8_t> expected = {
        0x36,                                // length of the TLVs
        0x01, 0x02, 0x12, 0x3A,              // USB supported
        0x02, 0x04, 0x7C, 0x12, 0x34, 0x56,  // serial: last four MAC bytes
        0x03, 0x02, 0x02, 0x32,              // USB enabled: FIDO2, OATH, PIV, U2F
        0x04, 0x01, 0x00,                    // form factor unknown
        0x05, 0x03, SCARD_YK_VERSION_MAJOR, SCARD_YK_VERSION_MINOR, SCARD_YK_VERSION_PATCH,
        0x06, 0x02, 0x00, 0x00,              // no auto-eject
        0x07, 0x01, 0x00,                    // challenge-response timeout not set
        0x08, 0x01, 0x00,                    // no device flags
        0x0A, 0x01, 0x00,                    // no lock code
        0x0D, 0x02, 0x02, 0x3A,              // served over the smart card interface
        0x0E, 0x02, 0x00, 0x30,              // of these enabled: OATH, PIV
        0x1B, 0x09, 'C', 'D', 'C', ' ', 'B', 'a', 'd', 'g', 'e',
        0x90, 0x00,
    };
    TEST_ASSERT_EQUAL_UINT(expected.size(), r.size());
    TEST_ASSERT_EQUAL_HEX8_ARRAY(expected.data(), r.data(), expected.size());
}

void test_enabled_follows_registrations(void) {
    select_mgmt();
    std::vector<uint8_t> r = transmit({0x00, 0x1D, 0x00, 0x00});
    // USB enabled TLV at offset 11: nothing registered, nothing announced.
    TEST_ASSERT_EQUAL_HEX8(0x03, r[11]);
    TEST_ASSERT_EQUAL_HEX8(0x00, r[13]);
    TEST_ASSERT_EQUAL_HEX8(0x00, r[14]);

    scard_mgmt_set_usb_enabled(SCARD_MGMT_CAP_U2F | SCARD_MGMT_CAP_FIDO2, true);
    scard_mgmt_set_usb_enabled(SCARD_MGMT_CAP_FIDO2, false);
    TEST_ASSERT_TRUE(scard_register_applet(&kPiv, false));
    r = transmit({0x00, 0x1D, 0x00, 0x00});
    TEST_ASSERT_EQUAL_HEX8(0x00, r[13]);
    TEST_ASSERT_EQUAL_HEX8(SCARD_MGMT_CAP_U2F | SCARD_MGMT_CAP_PIV, r[14]);
}

void test_serial_absent_without_mac(void) {
    g_mac_ok = false;
    select_mgmt();
    const std::vector<uint8_t> r = transmit({0x00, 0x1D, 0x00, 0x00});
    TEST_ASSERT_EQUAL_HEX16(0x9000, sw_of(r));
    TEST_ASSERT_EQUAL_UINT8(r.size() - 3, r[0]);
    for (size_t i = 1; i + 2 < r.size(); i += 2 + r[i + 1]) {
        TEST_ASSERT_NOT_EQUAL(0x02, r[i]);
    }
}

static constexpr uint16_t kFido = SCARD_MGMT_CAP_FIDO2 | SCARD_MGMT_CAP_U2F;
static const std::vector<uint8_t> kCode(16, 0xA7);
static const std::vector<uint8_t> kOtherCode(16, 0xB8);
static const std::vector<uint8_t> kNoCode(16, 0x00);

/** WRITE CONFIG with these TLVs. */
static uint16_t write_config(const std::vector<uint8_t>& tlvs) {
    std::vector<uint8_t> cmd = {0x00, 0x1C, 0x00, 0x00, (uint8_t)(tlvs.size() + 1), (uint8_t)tlvs.size()};
    cmd.insert(cmd.end(), tlvs.begin(), tlvs.end());
    return sw_of(transmit(cmd));
}

static std::vector<uint8_t> tlv(uint8_t tag, const std::vector<uint8_t>& value) {
    std::vector<uint8_t> out = {tag, (uint8_t)value.size()};
    out.insert(out.end(), value.begin(), value.end());
    return out;
}

static std::vector<uint8_t> caps_tlv(uint16_t caps) {
    return tlv(0x03, {(uint8_t)(caps >> 8), (uint8_t)caps});
}

static std::vector<uint8_t> operator+(std::vector<uint8_t> a, const std::vector<uint8_t>& b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

/** Value of a device info tag. */
static std::vector<uint8_t> info_value(uint8_t tag) {
    const std::vector<uint8_t> r = transmit({0x00, 0x1D, 0x00, 0x00});
    for (size_t i = 1; i + 2 < r.size(); i += 2 + r[i + 1]) {
        if (r[i] == tag) return std::vector<uint8_t>(r.begin() + i + 2, r.begin() + i + 2 + r[i + 1]);
    }
    return {};
}

static uint16_t enabled_caps(void) {
    const std::vector<uint8_t> v = info_value(0x03);
    return (uint16_t)(v.at(0) << 8 | v.at(1));
}

/** PIV and OATH registered, FIDO on, management selected. */
static void start_badge(void) {
    TEST_ASSERT_TRUE(scard_register_applet(&kPiv, true));
    TEST_ASSERT_TRUE(scard_register_applet(&kOath, false));
    scard_mgmt_set_usb_enabled(kFido, true);
    select_mgmt();
}

static uint16_t select_piv(void) {
    return sw_of(transmit({0x00, 0xA4, 0x04, 0x00, 0x05, 0xA0, 0x00, 0x00, 0x03, 0x08}));
}

void test_switch_off_and_on(void) {
    start_badge();
    TEST_ASSERT_EQUAL_HEX16(0x9000, select_piv());
    select_mgmt();
    TEST_ASSERT_EQUAL_HEX16(0x9000, write_config(caps_tlv(kFido | SCARD_MGMT_CAP_OATH)));
    TEST_ASSERT_EQUAL_INT(1, g_prompts);
    TEST_ASSERT_EQUAL_HEX16(0, g_change.caps_on);
    TEST_ASSERT_EQUAL_HEX16(SCARD_MGMT_CAP_PIV, g_change.caps_off);
    TEST_ASSERT_EQUAL_HEX16(kFido | SCARD_MGMT_CAP_OATH, enabled_caps());
    TEST_ASSERT_EQUAL_HEX16(0x6A82, select_piv());

    // Reboot: the applet stays hidden, and pre-SELECT traffic does not reach it either.
    scard_mgmt_init(&kHost);
    scard_reset();
    TEST_ASSERT_EQUAL_HEX16(0x6A82, sw_of(transmit({0x00, 0xCB, 0x3F, 0xFF})));
    TEST_ASSERT_EQUAL_HEX16(0x6A82, select_piv());

    // The badge menu switches it on again.
    TEST_ASSERT_FALSE(scard_mgmt_app_enabled(SCARD_MGMT_CAP_PIV));
    TEST_ASSERT_TRUE(scard_mgmt_set_app_enabled(SCARD_MGMT_CAP_PIV, true));
    TEST_ASSERT_EQUAL_HEX16(0x9000, select_piv());

    // A selected applet the menu switches off gets no further APDU.
    TEST_ASSERT_TRUE(scard_mgmt_set_app_enabled(SCARD_MGMT_CAP_PIV, false));
    TEST_ASSERT_EQUAL_HEX16(0x6A82, sw_of(transmit({0x00, 0xCB, 0x3F, 0xFF})));

    // The host switches it on.
    select_mgmt();
    TEST_ASSERT_EQUAL_HEX16(0x9000, write_config(tlv(0x0C, {}) + caps_tlv(kFido | SCARD_MGMT_CAP_OATH |
                                                                          SCARD_MGMT_CAP_PIV)));
    TEST_ASSERT_EQUAL_HEX16(SCARD_MGMT_CAP_PIV, g_applied_on);
    TEST_ASSERT_TRUE(g_reenumerate);
    TEST_ASSERT_EQUAL_HEX16(0x9000, select_piv());
}

void test_unchanged_config_asks_nothing(void) {
    start_badge();
    TEST_ASSERT_EQUAL_HEX16(0x9000, write_config(caps_tlv(enabled_caps()) + tlv(0x06, {0, 0}) +
                                                 tlv(0x07, {0}) + tlv(0x08, {0})));
    TEST_ASSERT_EQUAL_INT(0, g_prompts);
    TEST_ASSERT_EQUAL_INT(0, g_applied);
}

/** \brief A module the user stopped is not marked as switched off by an unrelated change. */
void test_stopped_module_is_not_switched_off(void) {
    start_badge();
    scard_unregister_applet("piv");
    TEST_ASSERT_EQUAL_HEX16(0x9000, write_config(caps_tlv(kFido)));
    TEST_ASSERT_TRUE(scard_mgmt_app_enabled(SCARD_MGMT_CAP_PIV));
    TEST_ASSERT_FALSE(scard_mgmt_app_enabled(SCARD_MGMT_CAP_OATH));
}

void test_fido_is_handed_to_the_badge(void) {
    start_badge();
    const uint16_t ccid = SCARD_MGMT_CAP_PIV | SCARD_MGMT_CAP_OATH;
    TEST_ASSERT_EQUAL_HEX16(0x6985, write_config(caps_tlv(ccid | SCARD_MGMT_CAP_FIDO2)));
    TEST_ASSERT_EQUAL_INT(0, g_prompts);
    TEST_ASSERT_EQUAL_HEX16(0x9000, write_config(caps_tlv(ccid)));
    TEST_ASSERT_EQUAL_INT(1, g_applied);
    TEST_ASSERT_EQUAL_HEX16(kFido, g_applied_off);
    TEST_ASSERT_EQUAL_HEX16(0, g_nvs["caps_off"]);
}

void test_fido_over_the_card_has_its_own_switch(void) {
    start_badge();
    TEST_ASSERT_TRUE(scard_register_applet(&kFidoCard, false));
    const uint16_t ccid = SCARD_MGMT_CAP_PIV | SCARD_MGMT_CAP_OATH;
    const uint16_t card = SCARD_MGMT_CAP_FIDO_CCID;
    const auto select_fido = [] {
        return sw_of(transmit({0x00, 0xA4, 0x04, 0x00, 0x08, 0xA0, 0x00, 0x00, 0x06, 0x47, 0x2F, 0x00, 0x01}));
    };
    TEST_ASSERT_EQUAL_HEX16(ccid | kFido | card, enabled_caps());

    // ykman 5 drops the bit when it switches FIDO2 and U2F off, ykman 6 keeps it:
    // the module stops, the switch of the applet stays on.
    for (const uint16_t request : {(uint16_t)(ccid | card), ccid}) {
        TEST_ASSERT_EQUAL_HEX16(0x9000, write_config(caps_tlv(request)));
        TEST_ASSERT_EQUAL_HEX16(kFido, g_applied_off);
        TEST_ASSERT_EQUAL_HEX16(0, g_applied_on);
        TEST_ASSERT_EQUAL_HEX16(0, g_nvs["caps_off"]);
    }
    // The bit alone does not start the module.
    scard_unregister_applet("fido");
    scard_mgmt_set_usb_enabled(kFido, false);
    const int applied = g_applied;
    TEST_ASSERT_EQUAL_HEX16(0x9000, write_config(caps_tlv(ccid | card)));
    TEST_ASSERT_EQUAL_INT(applied, g_applied);

    // ykman 5 drops the bit when it switches PIV off, and cannot bring it back.
    TEST_ASSERT_TRUE(scard_register_applet(&kFidoCard, false));
    scard_mgmt_set_usb_enabled(kFido, true);
    TEST_ASSERT_EQUAL_HEX16(0x9000, write_config(caps_tlv(SCARD_MGMT_CAP_OATH | kFido)));
    TEST_ASSERT_EQUAL_HEX16(SCARD_MGMT_CAP_PIV, g_applied_off);
    TEST_ASSERT_EQUAL_HEX16(SCARD_MGMT_CAP_OATH | kFido | card, enabled_caps());
    TEST_ASSERT_EQUAL_HEX16(0x9000, write_config(caps_tlv(ccid | kFido | card)));

    // Off by itself: only the applet goes.
    TEST_ASSERT_EQUAL_HEX16(0x9000, write_config(caps_tlv(ccid | kFido)));
    TEST_ASSERT_EQUAL_HEX16(card, g_applied_off);
    TEST_ASSERT_EQUAL_HEX16(ccid | kFido, enabled_caps());
    TEST_ASSERT_EQUAL_HEX16(0x6A82, select_fido());
    TEST_ASSERT_EQUAL_HEX16(0x9000, write_config(caps_tlv(ccid | kFido | card)));
    TEST_ASSERT_EQUAL_HEX16(0x9000, select_fido());
}

void test_writes_need_an_unlocked_badge_and_a_yes(void) {
    start_badge();
    const uint16_t before = enabled_caps();
    g_user_confirms = false;
    TEST_ASSERT_EQUAL_HEX16(0x6985, write_config(caps_tlv(kFido)));
    TEST_ASSERT_EQUAL_HEX16(0x6985, write_config(tlv(0x0A, kCode)));
    TEST_ASSERT_EQUAL_HEX16(0x6985, sw_of(transmit({0x00, 0x1F, 0x00, 0x00})));
    TEST_ASSERT_EQUAL_INT(3, g_prompts);
    g_user_confirms = true;
    g_locked = true;
    TEST_ASSERT_EQUAL_HEX16(0x6985, write_config(caps_tlv(kFido)));
    TEST_ASSERT_EQUAL_HEX16(0x6985, sw_of(transmit({0x00, 0x16, 0x11, 0x00, 0x04, 0x01, 0x00, 0x00, 0x00})));
    TEST_ASSERT_EQUAL_HEX16(0x6985, sw_of(transmit({0x00, 0x1F, 0x00, 0x00})));
    TEST_ASSERT_EQUAL_INT(3, g_prompts);
    TEST_ASSERT_EQUAL_HEX16(before, enabled_caps());
    TEST_ASSERT_EQUAL_INT(0, g_resets);
    TEST_ASSERT_TRUE(g_lock_record.empty());
    g_locked = false;
    scard_mgmt_init(nullptr);
    TEST_ASSERT_EQUAL_HEX16(0x6985, write_config(caps_tlv(kFido)));
}

void test_unusable_settings_are_refused(void) {
    start_badge();
    TEST_ASSERT_EQUAL_HEX16(0x6985, write_config(tlv(0x06, {0x00, 0x0A})));  // auto-eject
    TEST_ASSERT_EQUAL_HEX16(0x6985, write_config(tlv(0x08, {0x80})));        // touch-eject
    TEST_ASSERT_EQUAL_HEX16(0x6985, write_config(tlv(0x0E, {0x00, 0x20})));  // NFC
    TEST_ASSERT_EQUAL_HEX16(0x6985, write_config(tlv(0x17, {0x01})));
    TEST_ASSERT_EQUAL_HEX16(0x6985, write_config(caps_tlv(0)));
    TEST_ASSERT_EQUAL_HEX16(0x6A80, write_config(caps_tlv(0x0001)));         // Yubico OTP
    TEST_ASSERT_EQUAL_HEX16(0x6A80, write_config(tlv(0x55, {0x01})));
    TEST_ASSERT_EQUAL_HEX16(0x6A80, write_config(tlv(0x0B, {0x01})));
    TEST_ASSERT_EQUAL_HEX16(0x6A80, write_config({0x03, 0x05, 0x00}));       // value cut off
    TEST_ASSERT_EQUAL_HEX16(0x6A80, write_config({0x03}));
    TEST_ASSERT_EQUAL_HEX16(0x6A80, sw_of(transmit({0x00, 0x1C, 0x00, 0x00, 0x02, 0x05, 0x0C})));
    TEST_ASSERT_EQUAL_HEX16(0x6A80, sw_of(transmit({0x00, 0x1C, 0x00, 0x00})));
    TEST_ASSERT_EQUAL_INT(0, g_prompts);
}

void test_chalresp_timeout(void) {
    start_badge();
    TEST_ASSERT_EQUAL_HEX16(0x9000, write_config(tlv(0x07, {15})));
    scard_mgmt_init(&kHost);
    TEST_ASSERT_EQUAL_UINT8(15, info_value(0x07).at(0));
}

void test_lock_code(void) {
    start_badge();
    TEST_ASSERT_EQUAL_HEX16(0x9000, write_config(tlv(0x0A, kCode)));
    TEST_ASSERT_EQUAL_INT(SCARD_MGMT_LOCK_SET, g_change.lock);
    scard_mgmt_init(&kHost);
    TEST_ASSERT_EQUAL_UINT8(1, info_value(0x0A).at(0));
    TEST_ASSERT_EQUAL_HEX16(0x6982, write_config(caps_tlv(kFido)));
    TEST_ASSERT_EQUAL_HEX16(0x6982, sw_of(transmit({0x00, 0x16, 0x11, 0x00, 0x04, 0x01, 0x00, 0x00, 0x00})));
    TEST_ASSERT_EQUAL_HEX16(0x9000, write_config(tlv(0x0B, kCode) + caps_tlv(kFido)));

    // Change it, then remove it.
    TEST_ASSERT_EQUAL_HEX16(0x9000, write_config(tlv(0x0B, kCode) + tlv(0x0A, kOtherCode)));
    TEST_ASSERT_EQUAL_HEX16(0x63C0, write_config(tlv(0x0B, kCode) + tlv(0x0A, kNoCode)));
    TEST_ASSERT_EQUAL_HEX16(0x9000, write_config(tlv(0x0B, kOtherCode) + tlv(0x0A, kNoCode)));
    TEST_ASSERT_EQUAL_INT(SCARD_MGMT_LOCK_CLEAR, g_change.lock);
    TEST_ASSERT_EQUAL_UINT8(0, info_value(0x0A).at(0));
    TEST_ASSERT_TRUE(g_lock_record.empty());
}

void test_wrong_lock_codes_block(void) {
    start_badge();
    TEST_ASSERT_EQUAL_HEX16(0x9000, write_config(tlv(0x0A, kCode)));
    const int prompts = g_prompts;
    const std::vector<uint8_t> wrong = tlv(0x0B, kOtherCode) + caps_tlv(kFido);
    for (int i = 0; i < 3; i++) TEST_ASSERT_EQUAL_HEX16(0x63C0, write_config(wrong));
    const std::vector<uint8_t> right = tlv(0x0B, kCode) + caps_tlv(kFido);
    TEST_ASSERT_EQUAL_HEX16(0x6983, write_config(right));
    scard_reset();  // a card reset by the host brings no tries back
    select_mgmt();
    TEST_ASSERT_EQUAL_HEX16(0x6983, write_config(right));
    TEST_ASSERT_EQUAL_INT(prompts, g_prompts);

    g_lock_count++;  // the badge was locked and unlocked
    select_mgmt();
    TEST_ASSERT_EQUAL_HEX16(0x9000, write_config(right));
}

void test_unreadable_lock_state_refuses_writes(void) {
    start_badge();
    TEST_ASSERT_EQUAL_HEX16(0x9000, write_config(tlv(0x0A, kCode)));
    g_store_result = KeyStore::Result::UNAVAILABLE;
    TEST_ASSERT_EQUAL_HEX16(0x6985, write_config(tlv(0x0B, kCode) + caps_tlv(kFido)));
    g_nvs_error = ESP_FAIL;
    scard_mgmt_init(&kHost);
    TEST_ASSERT_EQUAL_UINT8(1, info_value(0x0A).at(0));
}

void test_failed_store_changes_nothing(void) {
    start_badge();
    const uint16_t before = enabled_caps();
    g_nvs_error = ESP_FAIL;
    TEST_ASSERT_EQUAL_HEX16(0x6581, write_config(caps_tlv(kFido)));
    TEST_ASSERT_FALSE(scard_mgmt_set_app_enabled(SCARD_MGMT_CAP_PIV, false));
    TEST_ASSERT_EQUAL_HEX16(before, enabled_caps());
    g_nvs_error = ESP_OK;
    g_store_result = KeyStore::Result::FULL;
    TEST_ASSERT_EQUAL_HEX16(0x6A84, write_config(tlv(0x0A, kCode)));
    TEST_ASSERT_EQUAL_UINT8(0, info_value(0x0A).at(0));
    TEST_ASSERT_EQUAL_INT(0, g_applied);
}

void test_set_mode(void) {
    start_badge();
    // CCID only with a challenge-response timeout: FIDO goes off.
    TEST_ASSERT_EQUAL_HEX16(0x9000, sw_of(transmit({0x00, 0x16, 0x11, 0x00, 0x04, 0x01, 0x0F, 0x00, 0x00})));
    TEST_ASSERT_EQUAL_HEX16(kFido, g_applied_off);
    TEST_ASSERT_EQUAL_UINT8(0x0F, info_value(0x07).at(0));
    // FIDO only: every card application goes off, management stays.
    TEST_ASSERT_EQUAL_HEX16(0x9000, sw_of(transmit({0x00, 0x16, 0x11, 0x00, 0x04, 0x03, 0x00, 0x00, 0x00})));
    TEST_ASSERT_EQUAL_HEX16(kFido, enabled_caps());
    // OTP only, touch-eject, an unknown code, other P1.
    TEST_ASSERT_EQUAL_HEX16(0x6985, sw_of(transmit({0x00, 0x16, 0x11, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00})));
    TEST_ASSERT_EQUAL_HEX16(0x6985, sw_of(transmit({0x00, 0x16, 0x11, 0x00, 0x04, 0x81, 0x00, 0x00, 0x00})));
    TEST_ASSERT_EQUAL_HEX16(0x6985, sw_of(transmit({0x00, 0x16, 0x11, 0x00, 0x04, 0x01, 0x00, 0x05, 0x00})));
    TEST_ASSERT_EQUAL_HEX16(0x6A80, sw_of(transmit({0x00, 0x16, 0x11, 0x00, 0x04, 0x07, 0x00, 0x00, 0x00})));
    TEST_ASSERT_EQUAL_HEX16(0x6A86, sw_of(transmit({0x00, 0x16, 0x13, 0x00, 0x04, 0x01, 0x00, 0x00, 0x00})));
}

/** \brief The OTP interface of a mode is the OTP application, which only CCID serves. Registers it, so this
 *         test comes last. */
void test_otp_application(void) {
    static const scard_mgmt_app_t kOtpApp = {"otp", "Yubico OTP", "mod_2fa", SCARD_MGMT_CAP_OTP, [] { return true; }};
    static const uint8_t kOtpAid[] = {0xA0, 0x00, 0x00, 0x05, 0x27, 0x20, 0x01};
    static const scard_applet_t kOtp = {"otp", kOtpAid, sizeof(kOtpAid), stub_process, nullptr, nullptr};
    TEST_ASSERT_TRUE(scard_mgmt_register_app(&kOtpApp));
    start_badge();
    TEST_ASSERT_TRUE(scard_register_applet(&kOtp, false));
    const auto set_mode = [](uint8_t code) {
        return sw_of(transmit({0x00, 0x16, 0x11, 0x00, 0x04, code, 0x00, 0x00, 0x00}));
    };
    const uint16_t cards = SCARD_MGMT_CAP_PIV | SCARD_MGMT_CAP_OATH;
    TEST_ASSERT_EQUAL_HEX16(cards | SCARD_MGMT_CAP_OTP | kFido, enabled_caps());
    TEST_ASSERT_EQUAL_HEX16(0x9000, set_mode(0x01));  // CCID
    TEST_ASSERT_EQUAL_HEX16(SCARD_MGMT_CAP_OTP | kFido, g_change.caps_off);
    TEST_ASSERT_EQUAL_HEX16(0x6A82, sw_of(transmit({0x00, 0xA4, 0x04, 0x00, 0x07, 0xA0, 0x00, 0x00, 0x05, 0x27, 0x20, 0x01})));
    TEST_ASSERT_EQUAL_HEX16(0x9000, set_mode(0x02));  // OTP and CCID
    TEST_ASSERT_EQUAL_HEX16(SCARD_MGMT_CAP_OTP, g_change.caps_on & (cards | SCARD_MGMT_CAP_OTP));
    TEST_ASSERT_EQUAL_HEX16(0x9000, set_mode(0x00));  // OTP
    TEST_ASSERT_EQUAL_HEX16(SCARD_MGMT_CAP_OTP, enabled_caps() & (cards | SCARD_MGMT_CAP_OTP));
    scard_unregister_applet("otp");
}

static const std::vector<uint8_t> kReset = {0x00, 0x1F, 0x00, 0x00};

static int apps_with_data(void) {
    int n = 0;
    for (bool has : g_has_data) n += has;
    return n;
}

/** \brief Every application is reset, also OpenPGP, whose module is stopped, and PIV, which is
 *         switched off; the configuration goes back to all applications on. */
void test_device_reset(void) {
    start_badge();
    TEST_ASSERT_EQUAL_HEX16(0x9000, write_config(caps_tlv(kFido | SCARD_MGMT_CAP_OATH) + tlv(0x07, {15})));
    TEST_ASSERT_EQUAL_HEX16(0x9000, sw_of(transmit(kReset)));
    TEST_ASSERT_TRUE(g_change.device_reset);
    TEST_ASSERT_EQUAL_INT(APP_COUNT, g_resets);
    TEST_ASSERT_EQUAL_INT(0, apps_with_data());
    TEST_ASSERT_TRUE(scard_mgmt_app_enabled(SCARD_MGMT_CAP_PIV));
    TEST_ASSERT_EQUAL_UINT8(0, info_value(0x07).at(0));
    TEST_ASSERT_EQUAL_HEX16(SCARD_MGMT_CAP_OPENPGP | SCARD_MGMT_CAP_FIDO_CCID, g_applied_on);
    TEST_ASSERT_EQUAL_HEX16(0, g_applied_off);
}

/** \brief One application fails: the others are reset, the answer is an error, a repeat finishes. */
void test_device_reset_partial_failure(void) {
    start_badge();
    TEST_ASSERT_EQUAL_HEX16(0x9000, write_config(tlv(0x07, {15})));
    g_reset_fails[APP_PIV] = true;
    TEST_ASSERT_EQUAL_HEX16(0x6581, sw_of(transmit(kReset)));
    TEST_ASSERT_EQUAL_INT(1, apps_with_data());
    TEST_ASSERT_TRUE(g_has_data[APP_PIV]);
    TEST_ASSERT_EQUAL_UINT8(15, info_value(0x07).at(0));

    g_reset_fails[APP_PIV] = false;
    g_nvs_error = ESP_FAIL;  // the configuration is not stored
    TEST_ASSERT_EQUAL_HEX16(0x6581, sw_of(transmit(kReset)));
    g_nvs_error = ESP_OK;
    TEST_ASSERT_EQUAL_HEX16(0x9000, sw_of(transmit(kReset)));
    TEST_ASSERT_EQUAL_INT(0, apps_with_data());
    TEST_ASSERT_EQUAL_UINT8(0, info_value(0x07).at(0));
}

void test_device_reset_refused(void) {
    start_badge();
    g_user_confirms = false;
    TEST_ASSERT_EQUAL_HEX16(0x6985, sw_of(transmit(kReset)));
    g_user_confirms = true;
    g_locked = true;
    TEST_ASSERT_EQUAL_HEX16(0x6985, sw_of(transmit(kReset)));
    g_locked = false;
    TEST_ASSERT_EQUAL_HEX16(0x6A86, sw_of(transmit({0x00, 0x1F, 0x01, 0x00})));
    TEST_ASSERT_EQUAL_HEX16(0x6700, sw_of(transmit({0x00, 0x1F, 0x00, 0x00, 0x01, 0x00})));

    // A lock code blocks it before anybody is asked; removing the code frees it.
    TEST_ASSERT_EQUAL_HEX16(0x9000, write_config(tlv(0x0A, kCode)));
    const int prompts = g_prompts;
    TEST_ASSERT_EQUAL_HEX16(0x6982, sw_of(transmit(kReset)));
    TEST_ASSERT_EQUAL_INT(prompts, g_prompts);
    TEST_ASSERT_EQUAL_INT(0, g_resets);
    TEST_ASSERT_EQUAL_INT(APP_COUNT, apps_with_data());
    TEST_ASSERT_EQUAL_HEX16(0x9000, write_config(tlv(0x0B, kCode) + tlv(0x0A, kNoCode)));
    TEST_ASSERT_EQUAL_HEX16(0x9000, sw_of(transmit(kReset)));
}

void test_other_commands(void) {
    select_mgmt();
    TEST_ASSERT_EQUAL_HEX16(0x6D00, sw_of(transmit({0x00, 0x50, 0x00, 0x00})));
    TEST_ASSERT_EQUAL_HEX16(0x6E00, sw_of(transmit({0x80, 0x1D, 0x00, 0x00})));
    TEST_ASSERT_EQUAL_HEX16(0x6A86, sw_of(transmit({0x00, 0x1D, 0x01, 0x00})));
    TEST_ASSERT_EQUAL_HEX16(0x6A86, sw_of(transmit({0x00, 0x1D, 0x00, 0x01})));
}

/** \brief Long device info: whole TLVs per page, each page but the last counts the pages left. */
void test_device_info_pages(void) {
    std::vector<uint8_t> all;
    for (uint8_t tag = 0x20; tag < 0x26; tag++) all = all + tlv(tag, std::vector<uint8_t>(100, tag));
    std::vector<uint8_t> joined;
    uint8_t page[256];
    for (uint8_t i = 0; i < 3; i++) {
        const size_t n = build_page(all.data(), all.size(), i, page);
        TEST_ASSERT_EQUAL_UINT(n - 1, page[0]);
        size_t end = n;
        if (i < 2) {
            end -= 3;
            const uint8_t more[] = {0x10, 0x01, (uint8_t)(2 - i)};
            TEST_ASSERT_EQUAL_HEX8_ARRAY(more, page + end, 3);
        }
        joined.insert(joined.end(), page + 1, page + end);
    }
    TEST_ASSERT_TRUE(joined == all);
    TEST_ASSERT_EQUAL_UINT(0, build_page(all.data(), all.size(), 3, page));
}

void test_otp_aid_not_matched(void) {
    const std::vector<uint8_t> r =
        transmit({0x00, 0xA4, 0x04, 0x00, 0x07, 0xA0, 0x00, 0x00, 0x05, 0x27, 0x20, 0x01});
    TEST_ASSERT_EQUAL_HEX16(0x6A82, sw_of(r));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_select_answers_version_text);
    RUN_TEST(test_reader_capabilities_and_name);
    RUN_TEST(test_device_info_encoding);
    RUN_TEST(test_enabled_follows_registrations);
    RUN_TEST(test_serial_absent_without_mac);
    RUN_TEST(test_switch_off_and_on);
    RUN_TEST(test_unchanged_config_asks_nothing);
    RUN_TEST(test_stopped_module_is_not_switched_off);
    RUN_TEST(test_fido_is_handed_to_the_badge);
    RUN_TEST(test_fido_over_the_card_has_its_own_switch);
    RUN_TEST(test_writes_need_an_unlocked_badge_and_a_yes);
    RUN_TEST(test_unusable_settings_are_refused);
    RUN_TEST(test_chalresp_timeout);
    RUN_TEST(test_lock_code);
    RUN_TEST(test_wrong_lock_codes_block);
    RUN_TEST(test_unreadable_lock_state_refuses_writes);
    RUN_TEST(test_failed_store_changes_nothing);
    RUN_TEST(test_set_mode);
    RUN_TEST(test_device_reset);
    RUN_TEST(test_device_reset_partial_failure);
    RUN_TEST(test_device_reset_refused);
    RUN_TEST(test_other_commands);
    RUN_TEST(test_device_info_pages);
    RUN_TEST(test_otp_aid_not_matched);
    RUN_TEST(test_otp_application);
    return UNITY_END();
}
