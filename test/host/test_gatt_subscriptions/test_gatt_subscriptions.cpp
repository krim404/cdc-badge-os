// Host unit tests for the GATT notification and indication routing
// (cdc_hal/GattSubscriptions.h):
//   - a subscriber on an unencrypted, unauthenticated or unbonded link gets no
//     notification or indication of a characteristic that requires a secure link
//   - indications go only to connections that enabled indications
//   - plaintext characteristics still reach any subscriber
//   - the secure subscriber is found regardless of the connection order
//   - CCCD updates, disconnects and a full table
//   - listing the subscriptions of one connection
// Run with: pio test -e native

#include <unity.h>

#include "cdc_hal/GattSubscriptions.h"

using cdc::hal::BleLinkSecurity;
using cdc::hal::GattSubscriptions;

static constexpr size_t kEntries = 4;
static constexpr uint16_t kStranger = 0;
static constexpr uint16_t kOwner = 1;
static constexpr uint16_t kReport = 0x0023;
static constexpr uint16_t kStatus = 0x0030;
static constexpr uint16_t kNone = GattSubscriptions<kEntries>::NO_CONNECTION;

static BleLinkSecurity g_sec[2];

static BleLinkSecurity securityOf(uint16_t conn) {
    return conn < 2 ? g_sec[conn] : BleLinkSecurity{};
}

static GattSubscriptions<kEntries> g_subs;

void setUp() {
    g_subs.clear();
    g_sec[kStranger] = BleLinkSecurity{};
    g_sec[kOwner] = BleLinkSecurity{true, true, true};
}

void tearDown() {}

static void test_unencrypted_subscriber_gets_no_secure_notification() {
    TEST_ASSERT_TRUE(g_subs.update(kStranger, kReport, true, false));
    TEST_ASSERT_FALSE(g_subs.mayNotify(kStranger, kReport, true, securityOf));
    TEST_ASSERT_EQUAL_UINT16(kNone, g_subs.secureSubscriber(kReport, securityOf));
}

static void test_each_security_property_is_required() {
    g_subs.update(kStranger, kReport, true, false);
    const BleLinkSecurity partial[] = {
        {true, false, false},  // encrypted only (Just Works)
        {true, true, false},   // authenticated, not bonded
        {true, false, true},   // bonded, not authenticated
        {false, true, true},   // not encrypted
    };
    for (const auto& sec : partial) {
        g_sec[kStranger] = sec;
        TEST_ASSERT_FALSE(g_subs.mayNotify(kStranger, kReport, true, securityOf));
        TEST_ASSERT_EQUAL_UINT16(kNone, g_subs.secureSubscriber(kReport, securityOf));
    }
    g_sec[kStranger] = BleLinkSecurity{true, true, true};
    TEST_ASSERT_TRUE(g_subs.mayNotify(kStranger, kReport, true, securityOf));
}

static void test_plaintext_characteristic_reaches_any_subscriber() {
    g_subs.update(kStranger, kStatus, true, false);
    TEST_ASSERT_TRUE(g_subs.mayNotify(kStranger, kStatus, false, securityOf));
}

static void test_no_notification_without_subscription() {
    TEST_ASSERT_FALSE(g_subs.mayNotify(kOwner, kReport, false, securityOf));
    TEST_ASSERT_FALSE(g_subs.mayNotify(kOwner, kReport, true, securityOf));
    g_subs.update(kOwner, kStatus, true, false);
    TEST_ASSERT_FALSE(g_subs.mayNotify(kOwner, kReport, true, securityOf));
}

static void test_secure_subscriber_found_behind_stranger() {
    g_subs.update(kStranger, kReport, true, false);
    g_subs.update(kOwner, kReport, true, false);
    TEST_ASSERT_EQUAL_UINT16(kOwner, g_subs.secureSubscriber(kReport, securityOf));
}

static void test_secure_subscriber_gone_after_disconnect() {
    g_subs.update(kOwner, kReport, true, false);
    g_subs.update(kStranger, kReport, true, false);
    g_subs.dropConnection(kOwner);
    TEST_ASSERT_EQUAL_UINT16(kNone, g_subs.secureSubscriber(kReport, securityOf));
    TEST_ASSERT_FALSE(g_subs.mayNotify(kOwner, kReport, true, securityOf));
}

static void test_cccd_disable_and_indicate_only() {
    g_subs.update(kOwner, kReport, true, false);
    g_subs.update(kOwner, kReport, false, false);
    TEST_ASSERT_EQUAL_UINT16(kNone, g_subs.secureSubscriber(kReport, securityOf));
    g_subs.update(kOwner, kReport, false, true);
    TEST_ASSERT_FALSE(g_subs.mayNotify(kOwner, kReport, true, securityOf));
}

static void test_indication_needs_indicate_subscription() {
    g_subs.update(kOwner, kReport, true, false);
    TEST_ASSERT_FALSE(g_subs.mayIndicate(kOwner, kReport, true, securityOf));
    g_subs.update(kOwner, kReport, false, true);
    TEST_ASSERT_TRUE(g_subs.mayIndicate(kOwner, kReport, true, securityOf));
    g_subs.update(kOwner, kReport, true, true);
    TEST_ASSERT_TRUE(g_subs.mayIndicate(kOwner, kReport, true, securityOf));
    TEST_ASSERT_TRUE(g_subs.mayNotify(kOwner, kReport, true, securityOf));
    g_subs.dropConnection(kOwner);
    TEST_ASSERT_FALSE(g_subs.mayIndicate(kOwner, kReport, false, securityOf));
}

static void test_secure_indication_only_to_paired_subscriber() {
    g_subs.update(kStranger, kReport, false, true);
    g_subs.update(kOwner, kReport, false, true);
    TEST_ASSERT_FALSE(g_subs.mayIndicate(kStranger, kReport, true, securityOf));
    TEST_ASSERT_TRUE(g_subs.mayIndicate(kOwner, kReport, true, securityOf));
    TEST_ASSERT_TRUE(g_subs.mayIndicate(kStranger, kReport, false, securityOf));
}

static void test_full_table() {
    for (uint16_t attr = 0; attr < kEntries; attr++) {
        TEST_ASSERT_TRUE(g_subs.update(kOwner, attr, true, false));
    }
    TEST_ASSERT_FALSE(g_subs.update(kOwner, kReport, true, false));
    TEST_ASSERT_TRUE(g_subs.update(kOwner, 0, false, true));
    g_subs.update(kOwner, 1, false, false);
    TEST_ASSERT_TRUE(g_subs.update(kOwner, kReport, true, false));
    TEST_ASSERT_EQUAL_UINT16(kOwner, g_subs.secureSubscriber(kReport, securityOf));
}

static void test_for_each_of_lists_one_connection() {
    g_subs.update(kOwner, kReport, true, false);
    g_subs.update(kStranger, kReport, true, false);
    g_subs.update(kOwner, kStatus, false, true);
    uint16_t attrs[kEntries] = {};
    bool notify[kEntries] = {};
    size_t count = 0;
    g_subs.forEachOf(kOwner, [&](uint16_t attr, bool n) {
        attrs[count] = attr;
        notify[count++] = n;
    });
    TEST_ASSERT_EQUAL_size_t(2, count);
    TEST_ASSERT_EQUAL_UINT16(kReport, attrs[0]);
    TEST_ASSERT_TRUE(notify[0]);
    TEST_ASSERT_EQUAL_UINT16(kStatus, attrs[1]);
    TEST_ASSERT_FALSE(notify[1]);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_unencrypted_subscriber_gets_no_secure_notification);
    RUN_TEST(test_each_security_property_is_required);
    RUN_TEST(test_plaintext_characteristic_reaches_any_subscriber);
    RUN_TEST(test_no_notification_without_subscription);
    RUN_TEST(test_secure_subscriber_found_behind_stranger);
    RUN_TEST(test_secure_subscriber_gone_after_disconnect);
    RUN_TEST(test_cccd_disable_and_indicate_only);
    RUN_TEST(test_indication_needs_indicate_subscription);
    RUN_TEST(test_secure_indication_only_to_paired_subscriber);
    RUN_TEST(test_full_table);
    RUN_TEST(test_for_each_of_lists_one_connection);
    return UNITY_END();
}
