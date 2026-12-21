/**
 * \file
 * \brief Host unit test for the read and drift correction schedule of the
 *        RTC module (components/mod_rtc/include/mod_rtc/RtcSchedule.h).
 *
 * Covers the first read, the minimum time between reads, the daily drift
 * correction, the wrap of the 32-bit millisecond uptime and the largest
 * difference a correction applies.
 */

#include "../../../components/mod_rtc/include/mod_rtc/RtcSchedule.h"

#include <unity.h>

using namespace cdc::mod_rtc;

void setUp(void) {}
void tearDown(void) {}

static constexpr uint32_t kWrapMs = 0xFFFFFFFFu;

static void test_first_check_is_due(void) {
    TEST_ASSERT_TRUE(checkDue(false, 0, 0));
    TEST_ASSERT_TRUE(checkDue(false, 5, 1000));
}

static void test_check_at_most_once_per_interval(void) {
    TEST_ASSERT_FALSE(checkDue(true, 1000 + CHECK_INTERVAL_MS - 1, 1000));
    TEST_ASSERT_TRUE(checkDue(true, 1000 + CHECK_INTERVAL_MS, 1000));
}

static void test_check_across_counter_wrap(void) {
    const uint32_t last = kWrapMs - 10;
    TEST_ASSERT_FALSE(checkDue(true, last + 100, last));
    TEST_ASSERT_TRUE(checkDue(true, last + CHECK_INTERVAL_MS, last));
}

static void test_drift_sync_daily_and_only_when_found(void) {
    TEST_ASSERT_FALSE(driftSyncDue(false, DRIFT_SYNC_INTERVAL_MS, 0));
    TEST_ASSERT_FALSE(driftSyncDue(true, DRIFT_SYNC_INTERVAL_MS - 1, 0));
    TEST_ASSERT_TRUE(driftSyncDue(true, DRIFT_SYNC_INTERVAL_MS, 0));
    const uint32_t last = kWrapMs - 1000;
    TEST_ASSERT_TRUE(driftSyncDue(true, last + DRIFT_SYNC_INTERVAL_MS, last));
}

static void test_drift_correction_bound(void) {
    TEST_ASSERT_TRUE(driftCorrectable(0));
    TEST_ASSERT_TRUE(driftCorrectable(MAX_DRIFT_CORRECTION_S));
    TEST_ASSERT_TRUE(driftCorrectable(-MAX_DRIFT_CORRECTION_S));
    TEST_ASSERT_FALSE(driftCorrectable(MAX_DRIFT_CORRECTION_S + 1));
    TEST_ASSERT_FALSE(driftCorrectable(-3600));  // module set to local time in UTC+1
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_first_check_is_due);
    RUN_TEST(test_check_at_most_once_per_interval);
    RUN_TEST(test_check_across_counter_wrap);
    RUN_TEST(test_drift_sync_daily_and_only_when_found);
    RUN_TEST(test_drift_correction_bound);
    return UNITY_END();
}
