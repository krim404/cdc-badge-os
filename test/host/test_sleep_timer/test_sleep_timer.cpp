/**
 * \file
 * \brief Host unit test for the minute-aligned light-sleep timer.
 *
 * Covers `lightSleepTimerUs`: an interval of a minute or more ends just after
 * a wall-clock minute boundary, on a set and an unset clock alike, so every
 * timer wakeup sees a new minute; a shorter interval and no interval run as
 * configured.
 * Run with: pio test -e native
 */

#include <initializer_list>

#include <unity.h>

#include "../../../components/cdc_hal/include/cdc_hal/ISleepController.h"

using cdc::hal::CLOCK_ALIGN_MARGIN_US;
using cdc::hal::CLOCK_MINUTE_S;
using cdc::hal::lightSleepTimerUs;

static constexpr int64_t kUsPerS = 1000000;
static constexpr int64_t kMinuteUs = CLOCK_MINUTE_S * kUsPerS;
/** \brief A set clock on a minute boundary. */
static constexpr int64_t kSetClockUs = 1797165240LL * kUsPerS;

void setUp(void) {}
void tearDown(void) {}

/** \brief Wakeup time of a timer armed at \p nowUs. */
static int64_t wakeAt(uint32_t intervalS, int64_t nowUs) {
    return nowUs + static_cast<int64_t>(lightSleepTimerUs(intervalS, nowUs));
}

static void test_minute_interval_wakes_after_next_boundary(void) {
    for (int64_t base : {int64_t{0}, kSetClockUs}) {
        for (int64_t intoMinute : {int64_t{0}, int64_t{1}, 17 * kUsPerS + 250000, kMinuteUs - 1}) {
            const int64_t now = base + intoMinute;
            TEST_ASSERT_EQUAL_INT64(base + kMinuteUs + static_cast<int64_t>(CLOCK_ALIGN_MARGIN_US),
                                    wakeAt(CLOCK_MINUTE_S, now));
        }
    }
}

static void test_wakeups_stay_on_the_minute(void) {
    int64_t now = kSetClockUs + 42 * kUsPerS + 123456;
    for (int i = 0; i < 1000; ++i) {
        now = wakeAt(CLOCK_MINUTE_S, now);
        TEST_ASSERT_EQUAL_INT64(static_cast<int64_t>(CLOCK_ALIGN_MARGIN_US), now % kMinuteUs);
    }
}

static void test_longer_interval_ends_on_a_boundary_within_it(void) {
    const uint32_t fiveMinutesS = 5 * CLOCK_MINUTE_S;
    const int64_t now = kSetClockUs + 30 * kUsPerS;
    const int64_t wake = wakeAt(fiveMinutesS, now);
    TEST_ASSERT_EQUAL_INT64(static_cast<int64_t>(CLOCK_ALIGN_MARGIN_US), wake % kMinuteUs);
    TEST_ASSERT_EQUAL_INT64(kSetClockUs + 5 * kMinuteUs + static_cast<int64_t>(CLOCK_ALIGN_MARGIN_US), wake);
}

static void test_short_and_no_interval_run_unaligned(void) {
    TEST_ASSERT_EQUAL_UINT64(0, lightSleepTimerUs(0, kSetClockUs + 7));
    TEST_ASSERT_EQUAL_UINT64(10 * kUsPerS, lightSleepTimerUs(10, kSetClockUs + 7));
    TEST_ASSERT_EQUAL_UINT64((CLOCK_MINUTE_S - 1) * kUsPerS, lightSleepTimerUs(CLOCK_MINUTE_S - 1, 0));
}

static void test_clock_before_epoch_still_aligns(void) {
    const int64_t now = -kMinuteUs + 20 * kUsPerS;
    TEST_ASSERT_EQUAL_INT64(static_cast<int64_t>(CLOCK_ALIGN_MARGIN_US), wakeAt(CLOCK_MINUTE_S, now));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_minute_interval_wakes_after_next_boundary);
    RUN_TEST(test_wakeups_stay_on_the_minute);
    RUN_TEST(test_longer_interval_ends_on_a_boundary_within_it);
    RUN_TEST(test_short_and_no_interval_run_unaligned);
    RUN_TEST(test_clock_before_epoch_still_aligns);
    return UNITY_END();
}
