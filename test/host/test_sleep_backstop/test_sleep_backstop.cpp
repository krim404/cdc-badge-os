/**
 * \file
 * \brief Host unit test for the timeout plan of the light-sleep backstop.
 *
 * Covers `sleepBackstopPlan`: a timer that fits the watchdog range counts in
 * sleep and runs out the margin after the timer wakeup, so a healthy sleep
 * never reaches it; no timer or a timer beyond the range counts awake time only.
 * Run with: pio test -e native
 */

#include <unity.h>

#include "../../../components/cdc_core/include/cdc_core/SleepBackstop.h"

using cdc::core::kSleepBackstopMarginS;
using cdc::core::SleepBackstopPlan;
using cdc::core::sleepBackstopPlan;

/** \brief Watchdog range at the nominal RC_FAST/256 slow clock: 2^32 ticks at 68359 Hz. */
static constexpr uint64_t kMaxS = 62830;

/** \brief Longest light-sleep interval the firmware accepts. */
static constexpr uint64_t kLongestIntervalS = 86400;

void setUp(void) {}
void tearDown(void) {}

static void test_timer_counts_in_sleep_with_margin(void) {
    const SleepBackstopPlan plan = sleepBackstopPlan(60, kMaxS);
    TEST_ASSERT_TRUE(plan.countsInSleep);
    TEST_ASSERT_EQUAL_UINT32(60 + kSleepBackstopMarginS, plan.seconds);
}

static void test_no_timer_counts_awake_time_only(void) {
    const SleepBackstopPlan plan = sleepBackstopPlan(0, kMaxS);
    TEST_ASSERT_FALSE(plan.countsInSleep);
    TEST_ASSERT_EQUAL_UINT32(kSleepBackstopMarginS, plan.seconds);
}

static void test_largest_timer_in_range(void) {
    const SleepBackstopPlan plan = sleepBackstopPlan(kMaxS - kSleepBackstopMarginS, kMaxS);
    TEST_ASSERT_TRUE(plan.countsInSleep);
    TEST_ASSERT_EQUAL_UINT32(kMaxS, plan.seconds);
}

static void test_timer_beyond_range_counts_awake_time_only(void) {
    const uint64_t timers[] = {kMaxS - kSleepBackstopMarginS + 1, kLongestIntervalS, UINT32_MAX, UINT64_MAX};
    for (uint64_t timerS : timers) {
        const SleepBackstopPlan plan = sleepBackstopPlan(timerS, kMaxS);
        TEST_ASSERT_FALSE(plan.countsInSleep);
        TEST_ASSERT_EQUAL_UINT32(kSleepBackstopMarginS, plan.seconds);
    }
}

static void test_counting_plan_always_outlasts_timer(void) {
    for (uint64_t timerS = 1; timerS <= kLongestIntervalS; ++timerS) {
        const SleepBackstopPlan plan = sleepBackstopPlan(timerS, kMaxS);
        if (!plan.countsInSleep) continue;
        TEST_ASSERT_TRUE(plan.seconds >= timerS + kSleepBackstopMarginS);
        TEST_ASSERT_TRUE(plan.seconds <= kMaxS);
    }
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_timer_counts_in_sleep_with_margin);
    RUN_TEST(test_no_timer_counts_awake_time_only);
    RUN_TEST(test_largest_timer_in_range);
    RUN_TEST(test_timer_beyond_range_counts_awake_time_only);
    RUN_TEST(test_counting_plan_always_outlasts_timer);
    return UNITY_END();
}
