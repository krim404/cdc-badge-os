/**
 * \file
 * \brief Host test of the BLE scan result table (cdc_hal/BleScanTable.h) with
 *        the real AD parser.
 *
 * Contracts:
 * - In a crowd a weak badge enters the full table and stays there, also when
 *   only its scan response names the badge service.
 * - A full table keeps the strongest devices; a weaker badge never replaces a
 *   stronger one.
 * - A caller with a short buffer gets the badges first.
 * - The badge mark follows the latest packets: it goes when the service does.
 * - A scan response adds the name and leaves the advertising data; a
 *   shortened name never replaces a complete one.
 */

#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

#include "cdc_hal/BleScanTable.h"
#include "cdc_msg/MessageProfile.h"
#include "../../../components/cdc_hal/src/BleAdvParser.cpp"

#include <unity.h>

using cdc::hal::BleScanResult;
using cdc::hal::BleScanTable;
using cdc::msg::kMsgServiceUuid;

namespace {

constexpr uint8_t kCapacity = cdc::hal::IBluetoothController::MAX_SCAN_RESULTS;
constexpr uint8_t kAdShortName = 0x08;
constexpr uint8_t kAdCompleteName = 0x09;
constexpr uint8_t kAdUuid128 = 0x07;
constexpr int8_t kWeak = -95;
constexpr int8_t kStrong = -40;

using Ad = std::vector<uint8_t>;

Ad ad(uint8_t type, const void* data, size_t len) {
    Ad out = {static_cast<uint8_t>(len + 1), type};
    const auto* p = static_cast<const uint8_t*>(data);
    out.insert(out.end(), p, p + len);
    return out;
}
Ad service() { return ad(kAdUuid128, kMsgServiceUuid, sizeof(kMsgServiceUuid)); }
Ad name(uint8_t type, const char* n) { return ad(type, n, std::strlen(n)); }

std::unique_ptr<BleScanTable> g_table;
BleScanResult g_out[kCapacity];

void packet(uint16_t id, int8_t rssi, const Ad& data, bool scanResponse = false) {
    const uint8_t mac[6] = {static_cast<uint8_t>(id), static_cast<uint8_t>(id >> 8), 1, 2, 3, 4};
    g_table->add({mac, 1, rssi, scanResponse, data.data(), static_cast<uint8_t>(data.size()), 0},
                 kMsgServiceUuid);
}

/// Entry of device \p id, or nullptr.
const BleScanResult* entry(uint16_t id) {
    const uint8_t n = g_table->copyTo(g_out, kCapacity);
    for (uint8_t i = 0; i < n; ++i) {
        if (g_out[i].mac[0] == static_cast<uint8_t>(id) && g_out[i].mac[1] == static_cast<uint8_t>(id >> 8)) {
            return &g_out[i];
        }
    }
    return nullptr;
}

constexpr uint16_t kCrowd = 300;
constexpr uint16_t kBadge = 1000;

void crowd(int8_t rssi) {
    for (uint16_t i = 0; i < kCrowd; ++i) packet(i, rssi, {});
}

}  // namespace

void setUp(void) { g_table = std::make_unique<BleScanTable>(); }
void tearDown(void) {}

static void test_weak_badge_survives_a_crowd(void) {
    crowd(kStrong);
    packet(kBadge, kWeak, service());
    TEST_ASSERT_NOT_NULL(entry(kBadge));
    TEST_ASSERT_TRUE(entry(kBadge)->badge);
    for (uint16_t i = 0; i < kCrowd; ++i) packet(kCrowd + i, kStrong + 10, {});
    TEST_ASSERT_NOT_NULL(entry(kBadge));
    TEST_ASSERT_EQUAL(kCapacity, g_table->count());
}

static void test_service_in_scan_response_marks_a_badge(void) {
    crowd(kStrong);
    packet(kBadge, kWeak, {});
    TEST_ASSERT_NULL(entry(kBadge));
    packet(kBadge, kWeak, service(), true);
    TEST_ASSERT_NOT_NULL(entry(kBadge));
    packet(kBadge, kWeak, {});  // the next advertising PDU
    TEST_ASSERT_TRUE(entry(kBadge)->badge);
}

static void test_full_table_keeps_the_strongest(void) {
    crowd(kWeak);
    packet(kBadge, kStrong, {});
    TEST_ASSERT_NOT_NULL(entry(kBadge));

    g_table->clear();
    for (uint16_t i = 0; i < kCapacity; ++i) packet(i, kStrong, service());
    packet(kBadge, kWeak, service());
    TEST_ASSERT_NULL(entry(kBadge));
    packet(kBadge, kStrong + 1, service());
    TEST_ASSERT_NOT_NULL(entry(kBadge));
}

static void test_short_buffer_gets_the_badges(void) {
    crowd(kStrong);
    packet(kBadge, kWeak, service());
    BleScanResult out[2];
    TEST_ASSERT_EQUAL(2, g_table->copyTo(out, 2));
    TEST_ASSERT_TRUE(out[0].badge);
    TEST_ASSERT_FALSE(out[1].badge);
}

static void test_badge_mark_goes_with_the_service(void) {
    packet(kBadge, kStrong, service());
    packet(kBadge, kStrong, {});
    TEST_ASSERT_FALSE(entry(kBadge)->badge);

    packet(kBadge, kStrong, service(), true);
    packet(kBadge, kStrong, {}, true);
    TEST_ASSERT_FALSE(entry(kBadge)->badge);
}

static void test_scan_response_adds_name_only(void) {
    const Ad pdu = name(kAdShortName, "Bad");
    packet(kBadge, kStrong, pdu);
    TEST_ASSERT_EQUAL_STRING("Bad", entry(kBadge)->name);
    packet(kBadge, kStrong, name(kAdCompleteName, "Badge"), true);
    packet(kBadge, kStrong, pdu);
    TEST_ASSERT_EQUAL_STRING("Badge", entry(kBadge)->name);
    TEST_ASSERT_EQUAL(pdu.size(), entry(kBadge)->advDataLen);
    TEST_ASSERT_EQUAL_MEMORY(pdu.data(), entry(kBadge)->advData, pdu.size());
}

static void test_nameless_device_shows_its_address(void) {
    packet(0x0201, kStrong, {});
    TEST_ASSERT_EQUAL_STRING("04:03:02:01:02:01", entry(0x0201)->name);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_weak_badge_survives_a_crowd);
    RUN_TEST(test_service_in_scan_response_marks_a_badge);
    RUN_TEST(test_full_table_keeps_the_strongest);
    RUN_TEST(test_short_buffer_gets_the_badges);
    RUN_TEST(test_badge_mark_goes_with_the_service);
    RUN_TEST(test_scan_response_adds_name_only);
    RUN_TEST(test_nameless_device_shows_its_address);
    return UNITY_END();
}
