// Host unit tests for the time limits of plugin calls
// (plugin_manager/PluginCallLimit.h):
//   - the busy limit per task and export
//   - a wait counts for the total time only, also while it runs
//   - many short waits do not hide busy time
//   - calls on the tick task have no total limit
//   - begin() starts afresh, the clock may wrap
// Run with: pio test -e native -f host/test_plugin_call_limit

#include <unity.h>
#include <cstdint>
#include <initializer_list>

#include "plugin_manager/PluginCallLimit.h"

using namespace cdc::plugin_manager;

void setUp() {}
void tearDown() {}

static PluginCallClock started(PluginCallLimits limits, uint32_t nowMs) {
    PluginCallClock clock;
    clock.begin(limits, nowMs);
    return clock;
}

static void test_busy_limit_per_task_and_export() {
    const PluginCallClock command = started(pluginCallLimits(true, false), 1000);
    TEST_ASSERT_FALSE(command.expired(1000 + kPluginMainBusyMaxMs - 1));
    TEST_ASSERT_TRUE(command.expired(1000 + kPluginMainBusyMaxMs));

    for (const PluginCallLimits limits : {pluginCallLimits(true, true), pluginCallLimits(false, false)}) {
        const PluginCallClock clock = started(limits, 1000);
        TEST_ASSERT_FALSE(clock.expired(1000 + kPluginLongBusyMaxMs - 1));
        TEST_ASSERT_TRUE(clock.expired(1000 + kPluginLongBusyMaxMs));
    }
}

static void test_wait_is_not_busy_time() {
    PluginCallClock clock = started(pluginCallLimits(true, false), 0);
    clock.beginWait(1000);
    TEST_ASSERT_FALSE(clock.expired(61000));
    clock.endWait(61000);
    // 1 s busy before the wait.
    TEST_ASSERT_FALSE(clock.expired(60000 + kPluginMainBusyMaxMs - 1));
    TEST_ASSERT_TRUE(clock.expired(60000 + kPluginMainBusyMaxMs));
}

static void test_total_limit_ends_waits_on_the_main_task_only() {
    PluginCallClock mainCall = started(pluginCallLimits(true, false), 0);
    mainCall.beginWait(0);
    TEST_ASSERT_FALSE(mainCall.expired(kPluginMainTotalMaxMs - 1));
    TEST_ASSERT_TRUE(mainCall.expired(kPluginMainTotalMaxMs));

    PluginCallClock tickCall = started(pluginCallLimits(false, false), 0);
    tickCall.beginWait(0);
    TEST_ASSERT_FALSE(tickCall.expired(10 * kPluginMainTotalMaxMs));
}

static void test_short_waits_do_not_hide_busy_time() {
    PluginCallClock clock = started(pluginCallLimits(true, false), 0);
    uint32_t now = 0;
    // Waits that return at once, 1 ms of plugin code between them.
    while (!clock.expired(now) && now < kPluginMainTotalMaxMs) {
        clock.beginWait(now);
        clock.endWait(now);
        ++now;
    }
    TEST_ASSERT_EQUAL_UINT32(kPluginMainBusyMaxMs, now);
}

static void test_begin_starts_afresh_and_the_clock_wraps() {
    PluginCallClock clock = started(pluginCallLimits(true, false), 0);
    clock.beginWait(10);
    const uint32_t start = UINT32_MAX - 1000;
    clock.begin(pluginCallLimits(true, false), start);
    TEST_ASSERT_FALSE(clock.expired(start + kPluginMainBusyMaxMs - 1));
    TEST_ASSERT_TRUE(clock.expired(start + kPluginMainBusyMaxMs));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_busy_limit_per_task_and_export);
    RUN_TEST(test_wait_is_not_busy_time);
    RUN_TEST(test_total_limit_ends_waits_on_the_main_task_only);
    RUN_TEST(test_short_waits_do_not_hide_busy_time);
    RUN_TEST(test_begin_starts_afresh_and_the_clock_wraps);
    return UNITY_END();
}
