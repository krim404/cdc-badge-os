/**
 * \file
 * \brief Host unit test for the display of text from untrusted sources.
 *
 * Covers the consent prompt of an incoming transfer
 * (cdc_os_ui/TransferConsent.h): type and size stay on the first two lines
 * whatever the sender name holds, the name is one line of display-safe text,
 * the translated label is shown literally. Covers the notice of a received
 * transfer: type and sender fit a toast on two lines. Covers the WiFi scan list
 * (cdc_os_ui/WifiScanList.h): labels are display-safe.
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

void setUp(void) {}
void tearDown(void) {}

namespace {

constexpr size_t kConsentSize = 160;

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
    // A no-break space becomes a space, so a name cannot steer the line break.
    cdc::ui::formatTransferConsent(out, sizeof(out), "Data", 1, "From:", "a\xC2\xA0" "b");
    TEST_ASSERT_EQUAL_STRING("Data\n1 B\nFrom: a b", out);
}

/// Text of a ToastView: it keeps 63 characters.
constexpr size_t kToastText = 64;

/// The received notice cuts type and sender to fit.
static void test_received_notice_fits_toast(void) {
    char out[kToastText];
    cdc::ui::formatReceivedNotice(out, sizeof(out), "Contact (vCard)", "from", "QA-A");
    TEST_ASSERT_EQUAL_STRING("Contact (vCard)\nfrom QA-A", out);

    const char* longType = "Message for a plugin with a really long display name";
    const char* longName = "A badge name of thirty-one char";
    cdc::ui::formatReceivedNotice(out, sizeof(out), longType, "from", longName);
    TEST_ASSERT_TRUE(std::strlen(out) <= kToastText - 1);
    TEST_ASSERT_EQUAL_MEMORY("Message for", out, 11);
    TEST_ASSERT_NOT_NULL(std::strstr(out, "\nfrom A badge"));
}

/// A control-only sender name shows as "?".
static void test_received_notice_unnamed_sender(void) {
    char out[kToastText];
    cdc::ui::formatReceivedNotice(out, sizeof(out), "Data", "from", "\x01\n");
    TEST_ASSERT_EQUAL_STRING("Data\nfrom ?", out);
}

/// The label is display-safe; the SSID keeps the received bytes for connecting.
static void test_scan_label_display_safe(void) {
    const cdc::ui::WifiItem item =
        cdc::ui::toWifiItem(scan("Free\n\x1B[2JWiFi", -50, WifiSecurity::OPEN));
    TEST_ASSERT_EQUAL_STRING("Free[2JWiFi", item.label);
    TEST_ASSERT_EQUAL_STRING("Free\n\x1B[2JWiFi", item.ssid);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_consent_layout_fixed);
    RUN_TEST(test_consent_label_literal);
    RUN_TEST(test_consent_name_fallback_and_cp437);
    RUN_TEST(test_received_notice_fits_toast);
    RUN_TEST(test_received_notice_unnamed_sender);
    RUN_TEST(test_scan_label_display_safe);
    return UNITY_END();
}
