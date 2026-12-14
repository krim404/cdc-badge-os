/**
 * \file
 * \brief Host unit test for the USB keep-unlocked mode state machine.
 *
 * Covers `UsbKeepUnlocked`: the mode starts only with an enumerated USB host,
 * end() (USB disconnect, bus suspend, manual lock) stops it, the time limit
 * stops it, a limit of 0 never does, and a new instance (restart) starts
 * inactive.
 * Run with: pio test -e native
 */

#include <unity.h>

#include "../../../components/cdc_core/src/UsbKeepUnlocked.cpp"

extern "C" void feedback_report(feedback_service_t, feedback_op_t, feedback_result_t) {}

using cdc::core::UsbKeepUnlocked;

static constexpr uint32_t MS_PER_MIN_TEST = 60u * 1000u;
static constexpr uint16_t LIMIT_MIN = 30;
static constexpr uint32_t T0 = 1000;

void setUp(void) {}
void tearDown(void) {}

static void test_not_offered_without_host(void) {
    UsbKeepUnlocked mode;
    TEST_ASSERT_FALSE(mode.isActive());
    TEST_ASSERT_FALSE(mode.activate(false, T0, LIMIT_MIN));
    TEST_ASSERT_FALSE(mode.isActive());
}

static void test_starts_with_host(void) {
    UsbKeepUnlocked mode;
    TEST_ASSERT_TRUE(mode.activate(true, T0, LIMIT_MIN));
    TEST_ASSERT_TRUE(mode.isActive());
}

static void test_end_stops_mode(void) {
    UsbKeepUnlocked mode;
    mode.activate(true, T0, UsbKeepUnlocked::LIMIT_NONE);
    mode.end();
    TEST_ASSERT_FALSE(mode.isActive());
    mode.end();
    TEST_ASSERT_FALSE(mode.isActive());
}

static void test_time_limit_ends_mode(void) {
    UsbKeepUnlocked mode;
    mode.activate(true, T0, LIMIT_MIN);
    const uint32_t limitMs = LIMIT_MIN * MS_PER_MIN_TEST;
    mode.tick(T0 + limitMs - 1);
    TEST_ASSERT_TRUE(mode.isActive());
    mode.tick(T0 + limitMs);
    TEST_ASSERT_FALSE(mode.isActive());
}

static void test_time_limit_across_clock_wrap(void) {
    UsbKeepUnlocked mode;
    const uint32_t start = UINT32_MAX - MS_PER_MIN_TEST;
    mode.activate(true, start, LIMIT_MIN);
    mode.tick(start + 2 * MS_PER_MIN_TEST);
    TEST_ASSERT_TRUE(mode.isActive());
    mode.tick(start + LIMIT_MIN * MS_PER_MIN_TEST);
    TEST_ASSERT_FALSE(mode.isActive());
}

static void test_limit_zero_never_ends(void) {
    UsbKeepUnlocked mode;
    mode.activate(true, T0, UsbKeepUnlocked::LIMIT_NONE);
    mode.tick(T0 + UsbKeepUnlocked::LIMIT_MAX_MIN * MS_PER_MIN_TEST);
    mode.tick(UINT32_MAX);
    TEST_ASSERT_TRUE(mode.isActive());
}

static void test_reactivation_restarts_limit(void) {
    UsbKeepUnlocked mode;
    const uint32_t limitMs = LIMIT_MIN * MS_PER_MIN_TEST;
    mode.activate(true, T0, LIMIT_MIN);
    mode.activate(true, T0 + limitMs - 1, LIMIT_MIN);
    mode.tick(T0 + limitMs);
    TEST_ASSERT_TRUE(mode.isActive());
}

static void test_refused_start_keeps_running_mode(void) {
    UsbKeepUnlocked mode;
    mode.activate(true, T0, LIMIT_MIN);
    TEST_ASSERT_FALSE(mode.activate(false, T0 + 1, UsbKeepUnlocked::LIMIT_NONE));
    TEST_ASSERT_TRUE(mode.isActive());
    mode.tick(T0 + LIMIT_MIN * MS_PER_MIN_TEST);
    TEST_ASSERT_FALSE(mode.isActive());
}

static void test_ended_mode_needs_new_start(void) {
    UsbKeepUnlocked mode;
    mode.activate(true, T0, LIMIT_MIN);
    mode.end();
    mode.tick(T0 + 1);
    TEST_ASSERT_FALSE(mode.isActive());
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_not_offered_without_host);
    RUN_TEST(test_starts_with_host);
    RUN_TEST(test_end_stops_mode);
    RUN_TEST(test_time_limit_ends_mode);
    RUN_TEST(test_time_limit_across_clock_wrap);
    RUN_TEST(test_limit_zero_never_ends);
    RUN_TEST(test_reactivation_restarts_limit);
    RUN_TEST(test_refused_start_keeps_running_mode);
    RUN_TEST(test_ended_mode_needs_new_start);
    return UNITY_END();
}
