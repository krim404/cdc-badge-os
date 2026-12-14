/**
 * \file
 * \brief Host unit test for the lock-screen light-sleep wakeup decision.
 *
 * Covers `wakeupEndsSleep`: USB presence always wakes fully, keypad activity
 * wakes on a GPIO and on a timer wakeup, a timer or charger-only wakeup without
 * keypad activity re-enters sleep, and an unknown source wakes fully.
 * Run with: pio test -e native
 */

#include <unity.h>

#include "../../../components/cdc_os_ui/include/cdc_os_ui/SleepManager.h"

using cdc::hal::WakeupSource;
using cdc::ui::wakeupEndsSleep;

void setUp(void) {}
void tearDown(void) {}

static void test_usb_always_wakes(void) {
    TEST_ASSERT_TRUE(wakeupEndsSleep(WakeupSource::TIMER, true, false));
    TEST_ASSERT_TRUE(wakeupEndsSleep(WakeupSource::GPIO, true, false));
    TEST_ASSERT_TRUE(wakeupEndsSleep(WakeupSource::UNKNOWN, true, false));
}

static void test_key_on_gpio_wakeup_wakes(void) {
    TEST_ASSERT_TRUE(wakeupEndsSleep(WakeupSource::GPIO, false, true));
}

static void test_charger_only_wakeup_sleeps_again(void) {
    TEST_ASSERT_FALSE(wakeupEndsSleep(WakeupSource::GPIO, false, false));
}

static void test_plain_timer_wakeup_sleeps_again(void) {
    TEST_ASSERT_FALSE(wakeupEndsSleep(WakeupSource::TIMER, false, false));
}

static void test_key_on_timer_wakeup_wakes(void) {
    TEST_ASSERT_TRUE(wakeupEndsSleep(WakeupSource::TIMER, false, true));
}

static void test_unknown_source_wakes(void) {
    TEST_ASSERT_TRUE(wakeupEndsSleep(WakeupSource::UNKNOWN, false, false));
    TEST_ASSERT_TRUE(wakeupEndsSleep(WakeupSource::EXT1, false, false));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_usb_always_wakes);
    RUN_TEST(test_key_on_gpio_wakeup_wakes);
    RUN_TEST(test_charger_only_wakeup_sleeps_again);
    RUN_TEST(test_plain_timer_wakeup_sleeps_again);
    RUN_TEST(test_key_on_timer_wakeup_wakes);
    RUN_TEST(test_unknown_source_wakes);
    return UNITY_END();
}
