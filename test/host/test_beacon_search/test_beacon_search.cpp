/**
 * \file
 * \brief Host unit test for the rules of the background beacon search
 *        (cdc_msg/BeaconSearchPolicy.h).
 *
 * Contracts:
 * - A badge is new on its first sighting and again once it was not seen for
 *   kBeaconNewAfterS; a sighting within that time is not new and renews it.
 * - countRecent() counts the badges seen within kBeaconNewAfterS.
 * - A full table makes room by replacing the badge seen longest ago.
 * - The search slot changes every kBeaconSearchPeriodS of wall-clock time,
 *   also on an unset clock before the epoch.
 * Run with: pio test -e native
 */

#include <unity.h>

#include "cdc_msg/BeaconSearchPolicy.h"

using cdc::msg::BeaconSeenTable;
using cdc::msg::beaconSearchSlot;
using cdc::msg::kBeaconNewAfterS;
using cdc::msg::kBeaconSearchPeriodS;
using cdc::msg::kBeaconSeenCapacity;

namespace {

constexpr uint32_t kStartS = 1000;
constexpr int64_t kUsPerS = 1000000;

/** \brief A distinct address per index. */
struct Addr {
    uint8_t a[6];
};
Addr addrOf(uint8_t i) { return {{0xC0, 0xDE, 0x00, 0x00, 0x01, i}}; }

}  // namespace

void setUp(void) {}
void tearDown(void) {}

static void test_first_sighting_is_new_and_repeat_within_hour_is_not(void) {
    BeaconSeenTable t;
    const Addr a = addrOf(1);
    TEST_ASSERT_TRUE(t.observe(a.a, "Alice", kStartS));
    TEST_ASSERT_FALSE(t.observe(a.a, "Alice", kStartS + kBeaconNewAfterS - 1));
    // The repeat renewed the sighting, so the hour counts from there.
    TEST_ASSERT_FALSE(t.observe(a.a, "Alice", kStartS + 2 * kBeaconNewAfterS - 2));
    TEST_ASSERT_EQUAL_UINT8(1, t.countRecent(kStartS + 2 * kBeaconNewAfterS - 2));
}

static void test_badge_is_new_again_after_an_hour_unseen(void) {
    BeaconSeenTable t;
    const Addr a = addrOf(1);
    TEST_ASSERT_TRUE(t.observe(a.a, "Alice", kStartS));
    TEST_ASSERT_EQUAL_UINT8(0, t.countRecent(kStartS + kBeaconNewAfterS));
    TEST_ASSERT_TRUE(t.observe(a.a, "Alice", kStartS + kBeaconNewAfterS));
}

static void test_count_includes_only_recent_badges(void) {
    BeaconSeenTable t;
    const Addr a = addrOf(1);
    const Addr b = addrOf(2);
    t.observe(a.a, "A", kStartS);
    t.observe(b.a, "B", kStartS + 600);
    TEST_ASSERT_EQUAL_UINT8(2, t.countRecent(kStartS + 600));
    TEST_ASSERT_EQUAL_UINT8(1, t.countRecent(kStartS + kBeaconNewAfterS));
    TEST_ASSERT_EQUAL_UINT8(0, t.countRecent(kStartS + 600 + kBeaconNewAfterS));
    t.observe(a.a, "A", kStartS + 700);
    t.clear();
    TEST_ASSERT_EQUAL_UINT8(0, t.countRecent(kStartS + 700));
}

static void test_full_table_replaces_the_oldest_sighting(void) {
    BeaconSeenTable t;
    for (uint8_t i = 0; i < kBeaconSeenCapacity; ++i) {
        const Addr a = addrOf(i);
        TEST_ASSERT_TRUE(t.observe(a.a, "x", kStartS + i));
    }
    TEST_ASSERT_EQUAL_UINT8(kBeaconSeenCapacity, t.countRecent(kStartS + kBeaconSeenCapacity));

    const Addr extra = addrOf(kBeaconSeenCapacity);
    TEST_ASSERT_TRUE(t.observe(extra.a, "x", kStartS + kBeaconSeenCapacity));
    TEST_ASSERT_EQUAL_UINT8(kBeaconSeenCapacity, t.countRecent(kStartS + kBeaconSeenCapacity));

    // Badge 0 was seen longest ago and made room; badge 1 stayed.
    const Addr first = addrOf(0);
    const Addr second = addrOf(1);
    TEST_ASSERT_FALSE(t.observe(second.a, "x", kStartS + kBeaconSeenCapacity));
    TEST_ASSERT_TRUE(t.observe(first.a, "x", kStartS + kBeaconSeenCapacity));
}

static void test_search_slot_follows_the_wall_clock_period(void) {
    constexpr int64_t periodUs = static_cast<int64_t>(kBeaconSearchPeriodS) * kUsPerS;
    constexpr int64_t base = 1797165240LL * kUsPerS;  // a multiple of the period
    TEST_ASSERT_EQUAL_INT64(beaconSearchSlot(base), beaconSearchSlot(base + periodUs - 1));
    TEST_ASSERT_EQUAL_INT64(beaconSearchSlot(base) + 1, beaconSearchSlot(base + periodUs));
    TEST_ASSERT_EQUAL_INT64(0, beaconSearchSlot(0));
    TEST_ASSERT_EQUAL_INT64(-1, beaconSearchSlot(-1));
    TEST_ASSERT_EQUAL_INT64(-1, beaconSearchSlot(-periodUs));
    TEST_ASSERT_EQUAL_INT64(-2, beaconSearchSlot(-periodUs - 1));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_first_sighting_is_new_and_repeat_within_hour_is_not);
    RUN_TEST(test_badge_is_new_again_after_an_hour_unseen);
    RUN_TEST(test_count_includes_only_recent_badges);
    RUN_TEST(test_full_table_replaces_the_oldest_sighting);
    RUN_TEST(test_search_slot_follows_the_wall_clock_period);
    return UNITY_END();
}
