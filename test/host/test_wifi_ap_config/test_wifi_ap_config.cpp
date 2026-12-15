// Host unit tests for the soft-AP settings (cdc_hal/IWifiController.h, WifiApConfig):
//   - the SSID is fixed and carries no device identifier
//   - the access point uses WPA2-PSK with a password WPA2 accepts (8 to 63 characters)
//   - every password character comes from the alphabet and from its own random byte
//   - FTM sessions accept exactly the frame counts the driver takes
// Run with: pio test -e native -f host/test_wifi_ap_config

#include <unity.h>

#include "cdc_hal/IWifiController.h"

#include <cstring>
#include <initializer_list>

using cdc::hal::WifiApConfig;
using cdc::hal::WifiSecurity;

namespace {

/// WPA2-PSK passphrase length limits (IEEE 802.11i).
constexpr size_t kWpa2MinPassphrase = 8;
constexpr size_t kWpa2MaxPassphrase = 63;

}  // namespace

void setUp(void) {}
void tearDown(void) {}

void test_ssid_is_fixed_and_neutral(void) {
    TEST_ASSERT_EQUAL_STRING("CDC-Badge", WifiApConfig::SSID);
    // The driver's default SSID is ESP_ followed by MAC bytes; no format or
    // hex placeholder may end up in the name.
    TEST_ASSERT_NULL(std::strstr(WifiApConfig::SSID, "ESP_"));
    TEST_ASSERT_NULL(std::strchr(WifiApConfig::SSID, '%'));
}

void test_wpa2_with_password(void) {
    TEST_ASSERT_EQUAL(static_cast<int>(WifiSecurity::WPA2_PSK), static_cast<int>(WifiApConfig::SECURITY));

    WifiApConfig cfg;
    uint8_t random[WifiApConfig::PASSWORD_LEN] = {};
    cfg.setPassword(random);
    const size_t len = std::strlen(cfg.password);
    TEST_ASSERT_EQUAL(WifiApConfig::PASSWORD_LEN, len);
    TEST_ASSERT_TRUE(len >= kWpa2MinPassphrase && len <= kWpa2MaxPassphrase);
}

void test_password_uses_alphabet_and_every_byte(void) {
    WifiApConfig cfg;
    uint8_t random[WifiApConfig::PASSWORD_LEN];
    for (size_t i = 0; i < sizeof(random); ++i) random[i] = static_cast<uint8_t>(i * 37 + 200);
    cfg.setPassword(random);
    for (size_t i = 0; i < WifiApConfig::PASSWORD_LEN; ++i) {
        TEST_ASSERT_NOT_NULL(std::strchr(WifiApConfig::PASSWORD_ALPHABET, cfg.password[i]));
        TEST_ASSERT_EQUAL_CHAR(WifiApConfig::PASSWORD_ALPHABET[random[i] % WifiApConfig::ALPHABET_SIZE],
                               cfg.password[i]);
    }

    char first[sizeof(cfg.password)];
    std::memcpy(first, cfg.password, sizeof(first));
    random[WifiApConfig::PASSWORD_LEN - 1] ^= 1;
    cfg.setPassword(random);
    TEST_ASSERT_NOT_EQUAL(0, std::strcmp(first, cfg.password));
}

void test_alphabet_has_no_look_alikes(void) {
    TEST_ASSERT_EQUAL(32u, WifiApConfig::ALPHABET_SIZE);
    for (const char c : {'l', 'o', '0', '1'}) {
        TEST_ASSERT_NULL(std::strchr(WifiApConfig::PASSWORD_ALPHABET, c));
    }
}

void test_ftm_frame_counts(void) {
    for (int frames = 0; frames <= UINT8_MAX; ++frames) {
        const bool expected = frames == 0 || frames == 16 || frames == 24 || frames == 32 ||
                              frames == 64;
        TEST_ASSERT_EQUAL(expected, cdc::hal::isValidFtmFrameCount(static_cast<uint8_t>(frames)));
    }
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_ssid_is_fixed_and_neutral);
    RUN_TEST(test_wpa2_with_password);
    RUN_TEST(test_password_uses_alphabet_and_every_byte);
    RUN_TEST(test_alphabet_has_no_look_alikes);
    RUN_TEST(test_ftm_frame_counts);
    return UNITY_END();
}
