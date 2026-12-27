/**
 * \file
 * \brief Host unit test for the scan result tables (cdc_hal/WifiScanTable.h):
 *        strongest first, one entry per SSID and security type when merging,
 *        and a full table drops the weakest entry whatever the input order.
 */

#include <unity.h>

#include "cdc_hal/WifiScanTable.h"

#include <cstdio>

using cdc::hal::WifiScanResult;
using cdc::hal::WifiScanTable;
using cdc::hal::WifiSecurity;

void setUp(void) {}
void tearDown(void) {}

namespace {

constexpr uint8_t kCap = 4;

WifiScanResult ap(const char* ssid, int8_t rssi, WifiSecurity security = WifiSecurity::WPA2_PSK,
                  uint8_t channel = 1) {
    WifiScanResult r = {};
    std::strncpy(r.ssid, ssid, sizeof(r.ssid) - 1);
    r.rssi = rssi;
    r.channel = channel;
    r.security = security;
    return r;
}

}  // namespace

static void test_large_network_takes_one_entry(void) {
    WifiScanResult entries[kCap] = {};
    WifiScanTable table(entries, kCap, true);
    for (int i = 0; i < 100; ++i) table.add(ap("Congress", static_cast<int8_t>(-30 - i % 40)));
    table.add(ap("Small", -85));
    TEST_ASSERT_EQUAL_UINT8(2, table.count());
    TEST_ASSERT_EQUAL_STRING("Congress", entries[0].ssid);
    TEST_ASSERT_EQUAL_INT8(-30, entries[0].rssi);
    TEST_ASSERT_EQUAL_STRING("Small", entries[1].ssid);
}

/// The stronger access point replaces the entry with all its fields and moves it up.
static void test_stronger_access_point_moves_the_entry_up(void) {
    WifiScanResult entries[kCap] = {};
    WifiScanTable table(entries, kCap, true);
    table.add(ap("A", -50));
    table.add(ap("B", -60));
    table.add(ap("C", -70, WifiSecurity::WPA2_PSK, 6));
    table.add(ap("C", -40, WifiSecurity::WPA2_PSK, 11));
    TEST_ASSERT_EQUAL_UINT8(3, table.count());
    TEST_ASSERT_EQUAL_STRING("C", entries[0].ssid);
    TEST_ASSERT_EQUAL_UINT8(11, entries[0].channel);
    TEST_ASSERT_EQUAL_STRING("A", entries[1].ssid);
    TEST_ASSERT_EQUAL_STRING("B", entries[2].ssid);
}

/// An open access point with the name of a secured network is a separate entry.
static void test_same_ssid_other_security_is_separate(void) {
    WifiScanResult entries[kCap] = {};
    WifiScanTable table(entries, kCap, true);
    table.add(ap("Home", -70, WifiSecurity::WPA2_PSK));
    table.add(ap("Home", -40, WifiSecurity::OPEN));
    TEST_ASSERT_EQUAL_UINT8(2, table.count());
    TEST_ASSERT_EQUAL(WifiSecurity::OPEN, entries[0].security);
    TEST_ASSERT_EQUAL(WifiSecurity::WPA2_PSK, entries[1].security);
    TEST_ASSERT_EQUAL_INT8(-70, entries[1].rssi);
}

/// The kept entries are the strongest ones for every rotation of the input.
static void test_full_table_drops_the_weakest(void) {
    constexpr int kNetworks = 9;
    for (int shift = 0; shift < kNetworks; ++shift) {
        WifiScanResult entries[kCap] = {};
        WifiScanTable table(entries, kCap, true);
        for (int i = 0; i < kNetworks; ++i) {
            const int n = (i + shift) % kNetworks;
            char ssid[8];
            std::snprintf(ssid, sizeof(ssid), "N%d", n);
            table.add(ap(ssid, static_cast<int8_t>(-90)));
            table.add(ap(ssid, static_cast<int8_t>(-40 - n)));
        }
        TEST_ASSERT_EQUAL_UINT8(kCap, table.count());
        for (int i = 0; i < kCap; ++i) TEST_ASSERT_EQUAL_INT8(-40 - i, entries[i].rssi);
    }
}

static void test_unmerged_table_keeps_every_access_point(void) {
    WifiScanResult entries[kCap] = {};
    WifiScanTable table(entries, kCap, false);
    table.add(ap("Congress", -60));
    table.add(ap("Congress", -50));
    table.add(ap("", -55));
    TEST_ASSERT_EQUAL_UINT8(3, table.count());
    TEST_ASSERT_EQUAL_INT8(-50, entries[0].rssi);
    TEST_ASSERT_EQUAL_INT8(-55, entries[1].rssi);

    WifiScanResult out[2] = {};
    TEST_ASSERT_EQUAL_UINT8(2, table.copyTo(out, 2));
    TEST_ASSERT_EQUAL_INT8(-55, out[1].rssi);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_large_network_takes_one_entry);
    RUN_TEST(test_stronger_access_point_moves_the_entry_up);
    RUN_TEST(test_same_ssid_other_security_is_separate);
    RUN_TEST(test_full_table_drops_the_weakest);
    RUN_TEST(test_unmerged_table_keeps_every_access_point);
    return UNITY_END();
}
