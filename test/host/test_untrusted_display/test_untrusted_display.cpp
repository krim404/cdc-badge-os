/**
 * \file
 * \brief Host unit test for the display of text from untrusted sources.
 *
 * Covers the consent prompt of an incoming transfer
 * (cdc_os_ui/TransferConsent.h): type and size stay on the first two lines
 * whatever the sender name holds, the name is one line of display-safe text,
 * the translated label is shown literally. Covers the notice of a received
 * transfer: it fits a toast with its key hint whole. Covers the WiFi scan list
 * (cdc_os_ui/WifiScanList.h): one entry per SSID and security type with the
 * strongest signal, labels are display-safe.
 *
 * Compiles the real components/cdc_core/src/Cp437.cpp.
 */

#include "../../../components/cdc_core/src/Cp437.cpp"
#include "cdc_os_ui/TransferConsent.h"
#include "cdc_os_ui/WifiScanList.h"

#include <cstring>
#include <unity.h>

using cdc::hal::WifiScanResult;
using cdc::hal::WifiSecurity;
using cdc::ui::WifiItem;

void setUp(void) {}
void tearDown(void) {}

namespace {

constexpr size_t kConsentSize = 160;
constexpr uint8_t kItems = 8;

WifiScanResult scan(const char* ssid, int8_t rssi, WifiSecurity security)
{
    WifiScanResult r = {};
    std::strncpy(r.ssid, ssid, sizeof(r.ssid) - 1);
    r.rssi = rssi;
    r.security = security;
    return r;
}

}  // namespace

/// A sender name with line breaks cannot push the type and size out of place.
static void test_consent_layout_fixed(void) {
    char out[kConsentSize];
    cdc::ui::formatTransferConsent(out, sizeof(out), "Data", 4096, "From (unverified):",
                                   "Bob\n\nContact (vCard)\n12 B\n\n\n\n");
    TEST_ASSERT_EQUAL_STRING("Data\n4096 B\nFrom (unverified): BobContact (vCard)12 B", out);
}

/// The translated label is text: conversions in it are shown, not executed.
static void test_consent_label_literal(void) {
    char out[kConsentSize];
    cdc::ui::formatTransferConsent(out, sizeof(out), "Text message", 12, "%s %s %n %s", "Eve");
    TEST_ASSERT_EQUAL_STRING("Text message\n12 B\n%s %s %n %s Eve", out);
}

/// An empty name, or one with nothing printable, shows as "?"; UTF-8 becomes CP437.
static void test_consent_name_fallback_and_cp437(void) {
    char out[kConsentSize];
    cdc::ui::formatTransferConsent(out, sizeof(out), "Data", 1, "From:", "\x01\x02\n");
    TEST_ASSERT_EQUAL_STRING("Data\n1 B\nFrom: ?", out);
    cdc::ui::formatTransferConsent(out, sizeof(out), "Data", 1, "From:", "J\xC3\xBCrgen");
    TEST_ASSERT_EQUAL_STRING("Data\n1 B\nFrom: J\x81rgen", out);
}

/// Text of a ToastView: it keeps 63 characters.
constexpr size_t kToastText = 64;

/// The received notice keeps its hint whole and cuts type and sender to fit.
static void test_received_notice_fits_toast(void) {
    char out[kToastText];
    cdc::ui::formatReceivedNotice(out, sizeof(out), "Contact (vCard)", "from", "QA-A", "[Y] Open");
    TEST_ASSERT_EQUAL_STRING("Contact (vCard)\nfrom QA-A\n[Y] Open", out);

    const char* longType = "Message for a plugin with a really long display name";
    const char* longName = "A badge name of thirty-one char";
    const char* hint = "[Y] Open [N] Close";
    cdc::ui::formatReceivedNotice(out, sizeof(out), longType, "from", longName, hint);
    TEST_ASSERT_TRUE(std::strlen(out) <= kToastText - 1);
    const size_t len = std::strlen(out);
    TEST_ASSERT_EQUAL_STRING(hint, out + len - std::strlen(hint));
    TEST_ASSERT_EQUAL_MEMORY("Message for", out, 11);
    TEST_ASSERT_NOT_NULL(std::strstr(out, "\nfrom A badge"));
}

/// Without a hint the notice has two lines; a control-only name shows as "?".
static void test_received_notice_without_hint(void) {
    char out[kToastText];
    cdc::ui::formatReceivedNotice(out, sizeof(out), "Data", "from", "\x01\n", nullptr);
    TEST_ASSERT_EQUAL_STRING("Data\nfrom ?", out);
}

/// An open access point with the name of a secured network is a separate entry
/// and does not take over the security type of the secured one.
static void test_scan_same_ssid_other_security_separate(void) {
    const WifiScanResult raw[] = {
        scan("Home", -70, WifiSecurity::WPA2_PSK),
        scan("Home", -40, WifiSecurity::OPEN),
    };
    WifiItem items[kItems] = {};
    const uint8_t n = cdc::ui::mergeWifiScanResults(raw, 2, items, kItems);
    TEST_ASSERT_EQUAL_UINT8(2, n);
    TEST_ASSERT_EQUAL_STRING("Home", items[0].ssid);
    TEST_ASSERT_EQUAL(WifiSecurity::WPA2_PSK, items[0].security);
    TEST_ASSERT_EQUAL_INT8(-70, items[0].rssi);
    TEST_ASSERT_EQUAL_STRING("Home", items[1].ssid);
    TEST_ASSERT_EQUAL(WifiSecurity::OPEN, items[1].security);
    TEST_ASSERT_EQUAL_INT8(-40, items[1].rssi);
}

/// Access points with the same SSID and security type are one entry with the
/// strongest signal; empty SSIDs are skipped.
static void test_scan_same_network_merged(void) {
    const WifiScanResult raw[] = {
        scan("Office", -80, WifiSecurity::WPA2_PSK),
        scan("", -30, WifiSecurity::OPEN),
        scan("Office", -50, WifiSecurity::WPA2_PSK),
        scan("Office", -60, WifiSecurity::WPA2_PSK),
    };
    WifiItem items[kItems] = {};
    const uint8_t n = cdc::ui::mergeWifiScanResults(raw, 4, items, kItems);
    TEST_ASSERT_EQUAL_UINT8(1, n);
    TEST_ASSERT_EQUAL_STRING("Office", items[0].ssid);
    TEST_ASSERT_EQUAL_INT8(-50, items[0].rssi);
}

/// The label is display-safe; the SSID keeps the received bytes for connecting.
static void test_scan_label_display_safe(void) {
    const WifiScanResult raw[] = {scan("Free\n\x1B[2JWiFi", -50, WifiSecurity::OPEN)};
    WifiItem items[kItems] = {};
    TEST_ASSERT_EQUAL_UINT8(1, cdc::ui::mergeWifiScanResults(raw, 1, items, kItems));
    TEST_ASSERT_EQUAL_STRING("Free[2JWiFi", items[0].label);
    TEST_ASSERT_EQUAL_STRING("Free\n\x1B[2JWiFi", items[0].ssid);
}

/// No more than `cap` entries are written.
static void test_scan_capacity(void) {
    const WifiScanResult raw[] = {
        scan("A", -50, WifiSecurity::OPEN),
        scan("B", -50, WifiSecurity::OPEN),
        scan("C", -50, WifiSecurity::OPEN),
    };
    WifiItem items[2] = {};
    TEST_ASSERT_EQUAL_UINT8(2, cdc::ui::mergeWifiScanResults(raw, 3, items, 2));
    TEST_ASSERT_EQUAL_STRING("B", items[1].ssid);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_consent_layout_fixed);
    RUN_TEST(test_consent_label_literal);
    RUN_TEST(test_consent_name_fallback_and_cp437);
    RUN_TEST(test_received_notice_fits_toast);
    RUN_TEST(test_received_notice_without_hint);
    RUN_TEST(test_scan_same_ssid_other_security_separate);
    RUN_TEST(test_scan_same_network_merged);
    RUN_TEST(test_scan_label_display_safe);
    RUN_TEST(test_scan_capacity);
    return UNITY_END();
}
