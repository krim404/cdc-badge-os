// Host unit tests for the read-only Yubico management applet (cdc_scard/mgmt.cpp)
// behind the applet dispatcher:
//   - SELECT answers the shared Yubico version as text, as yubikit parses it
//   - GET DEVICE INFO encodes the TLVs of mgmt.h; enabled capabilities follow
//     the registered CCID applets and the HID capability mask
//   - the serial TLV is the last four MAC bytes and absent without a MAC
//   - write, mode and reset commands are refused with 6985, unknown commands
//     with 6D00, other pages with 6A86
//   - the Yubico OTP AID is not taken by the management applet
// Run with: pio test -e native

#include <unity.h>

#include <cstdint>
#include <cstring>
#include <vector>

#include "../../../components/cdc_scard/src/apdu.cpp"
#include "../../../components/cdc_scard/src/scard.cpp"
#include "../../../components/cdc_scard/src/mgmt.cpp"

extern "C" void log_write(log_level_t, const char*, const char*, ...) {}
namespace cdc::core {
void mainWatchdogPause() {}
void mainWatchdogResume() {}
}  // namespace cdc::core
extern "C" bool usb_applets_locked(void) { return false; }
extern "C" uint32_t usb_applets_lock_count(void) { return 0; }
extern "C" void feedback_report(feedback_service_t, feedback_op_t, feedback_result_t) {}

static const uint8_t kMac[6] = {0x24, 0x58, 0x7C, 0x12, 0x34, 0x56};
static bool g_mac_ok = true;
extern "C" esp_err_t esp_efuse_mac_get_default(uint8_t* mac) {
    if (!g_mac_ok) return ESP_FAIL;
    memcpy(mac, kMac, sizeof(kMac));
    return ESP_OK;
}

// Stub CCID applets standing in for the modules' registrations.
static int stub_process(const uint8_t*, size_t, uint8_t* resp, size_t) {
    resp[0] = 0x90;
    resp[1] = 0x00;
    return 2;
}
static const uint8_t kPivAid[] = {0xA0, 0x00, 0x00, 0x03, 0x08};
static const uint8_t kOathAid[] = {0xA0, 0x00, 0x00, 0x05, 0x27, 0x21, 0x01};
static const scard_applet_t kPiv = {"piv", kPivAid, sizeof(kPivAid), stub_process, nullptr, nullptr};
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
    scard_mgmt_set_usb_enabled(0xFFFF, false);
    TEST_ASSERT_TRUE(scard_register_applet(scard_mgmt_applet(), false));
}

void tearDown(void) {
    scard_unregister_applet("mgmt");
    scard_unregister_applet("piv");
    scard_unregister_applet("oath");
}

void test_select_answers_version_text(void) {
    const std::vector<uint8_t> r =
        transmit(std::vector<uint8_t>(kSelectMgmt, kSelectMgmt + sizeof(kSelectMgmt)));
    const std::vector<uint8_t> expected = {'5', '.', '4', '.', '3', 0x90, 0x00};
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
        0x19,                                // length of the TLVs
        0x01, 0x02, 0x02, 0x3A,              // USB supported
        0x02, 0x04, 0x7C, 0x12, 0x34, 0x56,  // serial: last four MAC bytes
        0x03, 0x02, 0x02, 0x32,              // USB enabled: FIDO2, OATH, PIV, U2F
        0x04, 0x01, 0x00,                    // form factor unknown
        0x05, 0x03, 0x05, 0x04, 0x03,        // version 5.4.3
        0x0A, 0x01, 0x00,                    // no lock code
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

void test_config_commands_refused(void) {
    select_mgmt();
    // WRITE CONFIG enabling OTP only, SET MODE, DEVICE RESET.
    TEST_ASSERT_EQUAL_HEX16(0x6985, sw_of(transmit({0x00, 0x1C, 0x00, 0x00, 0x05,
                                                    0x04, 0x03, 0x02, 0x00, 0x01})));
    TEST_ASSERT_EQUAL_HEX16(0x6985, sw_of(transmit({0x00, 0x16, 0x11, 0x00, 0x04,
                                                    0x06, 0x00, 0x00, 0x00})));
    TEST_ASSERT_EQUAL_HEX16(0x6985, sw_of(transmit({0x00, 0x1F, 0x00, 0x00})));
    TEST_ASSERT_EQUAL_HEX16(0x6D00, sw_of(transmit({0x00, 0x50, 0x00, 0x00})));
    TEST_ASSERT_EQUAL_HEX16(0x6E00, sw_of(transmit({0x80, 0x1D, 0x00, 0x00})));
    TEST_ASSERT_EQUAL_HEX16(0x6A86, sw_of(transmit({0x00, 0x1D, 0x01, 0x00})));
}

void test_otp_aid_not_matched(void) {
    const std::vector<uint8_t> r =
        transmit({0x00, 0xA4, 0x04, 0x00, 0x07, 0xA0, 0x00, 0x00, 0x05, 0x27, 0x20, 0x01});
    TEST_ASSERT_EQUAL_HEX16(0x6A82, sw_of(r));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_select_answers_version_text);
    RUN_TEST(test_device_info_encoding);
    RUN_TEST(test_enabled_follows_registrations);
    RUN_TEST(test_serial_absent_without_mac);
    RUN_TEST(test_config_commands_refused);
    RUN_TEST(test_otp_aid_not_matched);
    return UNITY_END();
}
