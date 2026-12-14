// Host unit tests for the feed and pause bookkeeping of the main-task watchdog
// (cdc_core/MainWatchdog.h, MainWatchdogState):
//   - expiry exactly at the timeout after the last feed
//   - a pause holds it off for any length, pauses nest
//   - the last resume counts as a feed
//   - a resume without a pause changes nothing
//   - the clock may wrap
// Run with: pio test -e native -f host/test_main_watchdog

#include <unity.h>
#include <cstdint>

#include "cdc_core/MainWatchdog.h"

using cdc::core::MainWatchdogState;
using cdc::core::kMainWatchdogTimeoutMs;

void setUp() {}
void tearDown() {}

static void test_expires_at_the_timeout() {
    MainWatchdogState s;
    s.feed(1000);
    TEST_ASSERT_FALSE(s.expired(1000 + kMainWatchdogTimeoutMs - 1));
    TEST_ASSERT_TRUE(s.expired(1000 + kMainWatchdogTimeoutMs));
    s.feed(1000 + kMainWatchdogTimeoutMs);
    TEST_ASSERT_FALSE(s.expired(1000 + kMainWatchdogTimeoutMs));
}

static void test_pause_holds_off_and_nests() {
    MainWatchdogState s;
    s.feed(0);
    s.pause();
    s.pause();
    TEST_ASSERT_TRUE(s.paused());
    TEST_ASSERT_FALSE(s.expired(10 * kMainWatchdogTimeoutMs));
    // One of two pauses ended: still paused, no feed yet.
    s.resume(10 * kMainWatchdogTimeoutMs);
    TEST_ASSERT_TRUE(s.paused());
    TEST_ASSERT_FALSE(s.expired(20 * kMainWatchdogTimeoutMs));
    // The last resume feeds: a full timeout from here.
    const uint32_t end = 20 * kMainWatchdogTimeoutMs;
    s.resume(end);
    TEST_ASSERT_FALSE(s.paused());
    TEST_ASSERT_EQUAL_UINT32(0, s.sinceFeedMs(end));
    TEST_ASSERT_FALSE(s.expired(end + kMainWatchdogTimeoutMs - 1));
    TEST_ASSERT_TRUE(s.expired(end + kMainWatchdogTimeoutMs));
}

static void test_resume_without_pause_is_ignored() {
    MainWatchdogState s;
    s.feed(500);
    s.resume(500 + kMainWatchdogTimeoutMs);
    TEST_ASSERT_FALSE(s.paused());
    TEST_ASSERT_TRUE(s.expired(500 + kMainWatchdogTimeoutMs));
    // A later pause still needs its own resume.
    s.pause();
    TEST_ASSERT_TRUE(s.paused());
}

static void test_clock_wrap() {
    MainWatchdogState s;
    const uint32_t start = UINT32_MAX - 1000;
    s.feed(start);
    TEST_ASSERT_FALSE(s.expired(start + 2000));  // wrapped, 2 s later
    TEST_ASSERT_TRUE(s.expired(start + kMainWatchdogTimeoutMs));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_expires_at_the_timeout);
    RUN_TEST(test_pause_holds_off_and_nests);
    RUN_TEST(test_resume_without_pause_is_ignored);
    RUN_TEST(test_clock_wrap);
    return UNITY_END();
}
