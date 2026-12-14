/**
 * \file
 * \brief Host unit test for the battery policy state machine.
 *
 * Covers `BatteryPolicy`: a level is entered only after the confirmation
 * samples, at the shallowest level they reached; a short dip does nothing;
 * the level rises only with the hysteresis margin; USB power always rests at
 * NORMAL; a sample without ADC result counts as CRITICAL.
 * Run with: pio test -e native
 */

#include <unity.h>

#include "../../../components/cdc_core/include/cdc_core/BatteryPolicy.h"

using cdc::core::BatteryLevel;
using cdc::core::BatteryPolicy;

static constexpr uint16_t kFullMv = 4100;
static constexpr uint16_t kStep = 20;  // BATV resolution
static constexpr int kConfirm = FEATURE_BATTERY_CONFIRM_SAMPLES;

void setUp(void) {}
void tearDown(void) {}

/** \brief Feeds \p count equal samples on battery. */
static BatteryLevel feed(BatteryPolicy& policy, uint16_t mv, int count) {
    BatteryLevel level = policy.level();
    for (int i = 0; i < count; ++i) level = policy.update(mv, false);
    return level;
}

static void test_level_needs_confirmation(void) {
    BatteryPolicy policy;
    const uint16_t low = FEATURE_BATTERY_LOW_MV - kStep;
    TEST_ASSERT_EQUAL(BatteryLevel::NORMAL, feed(policy, low, kConfirm - 1));
    TEST_ASSERT_EQUAL(BatteryLevel::LOW, feed(policy, low, 1));
}

static void test_short_dip_does_nothing(void) {
    BatteryPolicy policy;
    feed(policy, FEATURE_BATTERY_EMPTY_MV - kStep, kConfirm - 1);
    TEST_ASSERT_EQUAL(BatteryLevel::NORMAL, feed(policy, kFullMv, 1));
    TEST_ASSERT_EQUAL(BatteryLevel::NORMAL, feed(policy, FEATURE_BATTERY_EMPTY_MV - kStep, kConfirm - 1));
}

static void test_threshold_itself_is_not_below(void) {
    BatteryPolicy policy;
    TEST_ASSERT_EQUAL(BatteryLevel::NORMAL, feed(policy, FEATURE_BATTERY_LOW_MV, 2 * kConfirm));
    TEST_ASSERT_EQUAL(BatteryLevel::LOW, feed(policy, FEATURE_BATTERY_CRITICAL_MV, 2 * kConfirm));
    TEST_ASSERT_EQUAL(BatteryLevel::CRITICAL, feed(policy, FEATURE_BATTERY_EMPTY_MV, 2 * kConfirm));
}

static void test_confirmed_level_is_the_shallowest_sample(void) {
    BatteryPolicy policy;
    policy.update(FEATURE_BATTERY_EMPTY_MV - kStep, false);
    policy.update(FEATURE_BATTERY_CRITICAL_MV - kStep, false);
    for (int i = 2; i < kConfirm; ++i) policy.update(FEATURE_BATTERY_EMPTY_MV - kStep, false);
    TEST_ASSERT_EQUAL(BatteryLevel::CRITICAL, policy.level());
    TEST_ASSERT_EQUAL(BatteryLevel::EMPTY, feed(policy, FEATURE_BATTERY_EMPTY_MV - kStep, kConfirm));
}

static void test_direct_drop_to_empty(void) {
    BatteryPolicy policy;
    TEST_ASSERT_EQUAL(BatteryLevel::EMPTY, feed(policy, FEATURE_BATTERY_EMPTY_MV - kStep, kConfirm));
}

static void test_rise_needs_hysteresis(void) {
    BatteryPolicy policy;
    feed(policy, FEATURE_BATTERY_LOW_MV - kStep, kConfirm);
    TEST_ASSERT_EQUAL(BatteryLevel::LOW,
                      feed(policy, FEATURE_BATTERY_LOW_MV + FEATURE_BATTERY_HYSTERESIS_MV - kStep, 1));
    TEST_ASSERT_EQUAL(BatteryLevel::NORMAL,
                      feed(policy, FEATURE_BATTERY_LOW_MV + FEATURE_BATTERY_HYSTERESIS_MV, 1));
}

static void test_rise_steps_over_every_cleared_level(void) {
    BatteryPolicy policy;
    feed(policy, FEATURE_BATTERY_EMPTY_MV - kStep, kConfirm);
    TEST_ASSERT_EQUAL(BatteryLevel::CRITICAL,
                      feed(policy, FEATURE_BATTERY_EMPTY_MV + FEATURE_BATTERY_HYSTERESIS_MV, 1));
    TEST_ASSERT_EQUAL(BatteryLevel::NORMAL, feed(policy, kFullMv, 1));
}

static void test_usb_power_rests_at_normal(void) {
    BatteryPolicy policy;
    feed(policy, FEATURE_BATTERY_CRITICAL_MV - kStep, kConfirm);
    TEST_ASSERT_EQUAL(BatteryLevel::NORMAL, policy.update(0, true));
    for (int i = 0; i < 4 * kConfirm; ++i) {
        TEST_ASSERT_EQUAL(BatteryLevel::NORMAL, policy.update(FEATURE_BATTERY_EMPTY_MV - kStep, true));
    }
    // Pending samples from before USB do not count after it.
    feed(policy, FEATURE_BATTERY_LOW_MV - kStep, kConfirm - 1);
    policy.update(kFullMv, true);
    TEST_ASSERT_EQUAL(BatteryLevel::NORMAL, feed(policy, FEATURE_BATTERY_LOW_MV - kStep, kConfirm - 1));
}

static void test_missing_reading_counts_as_critical(void) {
    BatteryPolicy policy;
    TEST_ASSERT_EQUAL(BatteryLevel::NORMAL, feed(policy, 0, kConfirm - 1));
    TEST_ASSERT_EQUAL(BatteryLevel::CRITICAL, feed(policy, 0, 1));
    TEST_ASSERT_EQUAL(BatteryLevel::CRITICAL, feed(policy, 0, 2 * kConfirm));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_level_needs_confirmation);
    RUN_TEST(test_short_dip_does_nothing);
    RUN_TEST(test_threshold_itself_is_not_below);
    RUN_TEST(test_confirmed_level_is_the_shallowest_sample);
    RUN_TEST(test_direct_drop_to_empty);
    RUN_TEST(test_rise_needs_hysteresis);
    RUN_TEST(test_rise_steps_over_every_cleared_level);
    RUN_TEST(test_usb_power_rests_at_normal);
    RUN_TEST(test_missing_reading_counts_as_critical);
    return UNITY_END();
}
