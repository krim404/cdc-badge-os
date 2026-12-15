// Host unit tests for the badge check of host_ble_scan_is_badge: the
// message-transfer service UUID (cdc_msg/MessageProfile.h) found in the
// advertising data by BleAdvParser::findServiceUuid128:
//   - a complete or incomplete UUID128 list with the service is a badge,
//     also after a flags structure
//   - another UUID, a truncated list or a truncated AD structure is none
//   - empty advertising data is none
// Run with: pio test -e native -f host/test_beacon_uuid

#include <unity.h>

#include <cstdint>
#include <cstring>

#include "cdc_hal/IBluetoothController.h"
#include "cdc_msg/MessageProfile.h"
#include "../../../components/cdc_hal/src/BleAdvParser.cpp"

namespace {

using cdc::hal::BleAdvParser::findServiceUuid128;
using cdc::msg::kMsgServiceUuid;

constexpr uint8_t kAdFlags = 0x01;
constexpr uint8_t kAdIncompleteUuid128 = 0x06;
constexpr uint8_t kAdCompleteUuid128 = 0x07;
constexpr uint8_t kFlagsValue = 0x06;
constexpr size_t kUuidLen = sizeof(kMsgServiceUuid);
constexpr size_t kAdvMax = 31;

/// Advertising data built from AD structures.
struct Adv {
    uint8_t data[kAdvMax] = {};
    uint8_t len = 0;

    /// Appends one AD structure of \p type with \p n payload bytes.
    Adv& add(uint8_t type, const uint8_t* payload, size_t n) {
        data[len++] = static_cast<uint8_t>(n + 1);
        data[len++] = type;
        std::memcpy(data + len, payload, n);
        len = static_cast<uint8_t>(len + n);
        return *this;
    }

    bool isBadge() const { return findServiceUuid128(data, len, kMsgServiceUuid); }
};

const uint8_t kFlags[] = {kFlagsValue};

/// The service UUID with one byte changed.
struct OtherUuid {
    uint8_t v[kUuidLen];
    OtherUuid() {
        std::memcpy(v, kMsgServiceUuid, kUuidLen);
        v[0] ^= 0xFF;
    }
};

}  // namespace

void setUp() {}
void tearDown() {}

void test_complete_and_incomplete_lists_match() {
    Adv complete;
    complete.add(kAdFlags, kFlags, sizeof(kFlags)).add(kAdCompleteUuid128, kMsgServiceUuid, kUuidLen);
    TEST_ASSERT_TRUE(complete.isBadge());

    Adv incomplete;
    incomplete.add(kAdIncompleteUuid128, kMsgServiceUuid, kUuidLen);
    TEST_ASSERT_TRUE(incomplete.isBadge());
}

void test_other_uuid_and_truncation_do_not_match() {
    const OtherUuid other;
    Adv adv;
    adv.add(kAdCompleteUuid128, other.v, kUuidLen);
    TEST_ASSERT_FALSE(adv.isBadge());

    Adv shortList;
    shortList.add(kAdCompleteUuid128, kMsgServiceUuid, kUuidLen - 1);
    TEST_ASSERT_FALSE(shortList.isBadge());

    Adv cut;
    cut.add(kAdCompleteUuid128, kMsgServiceUuid, kUuidLen);
    cut.len--;
    TEST_ASSERT_FALSE(cut.isBadge());
}

void test_empty_data_is_no_badge() {
    TEST_ASSERT_FALSE(findServiceUuid128(nullptr, 0, kMsgServiceUuid));
    Adv flagsOnly;
    flagsOnly.add(kAdFlags, kFlags, sizeof(kFlags));
    TEST_ASSERT_FALSE(flagsOnly.isBadge());
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_complete_and_incomplete_lists_match);
    RUN_TEST(test_other_uuid_and_truncation_do_not_match);
    RUN_TEST(test_empty_data_is_no_badge);
    return UNITY_END();
}
