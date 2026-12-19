/**
 * \file
 * \brief Host unit test for the step order of the first-start onboarding
 *        (cdc_os_ui/Onboarding.h): every step leads to the next whether it ran
 *        or was skipped, the clock is set by hand only after a WiFi step
 *        without a connection, and the run ends after the welcome screen.
 */

#include "cdc_os_ui/Onboarding.h"

#include <unity.h>

using cdc::ui::nextOnboardingStep;
using cdc::ui::OnboardingStep;

void setUp() {}
void tearDown() {}

/// \brief Counts the steps from PROMPT to DONE.
static int stepsToDone(bool wifiConnected) {
    int count = 0;
    for (OnboardingStep s = OnboardingStep::PROMPT; s != OnboardingStep::DONE;
         s = nextOnboardingStep(s, wifiConnected)) {
        ++count;
        TEST_ASSERT_LESS_THAN(static_cast<int>(OnboardingStep::DONE) + 1, count);
    }
    return count;
}

void test_order_without_wifi(void) {
    static constexpr OnboardingStep kExpected[] = {
        OnboardingStep::PROMPT, OnboardingStep::LANGUAGE, OnboardingStep::NAME,
        OnboardingStep::TIMEZONE, OnboardingStep::WIFI, OnboardingStep::DATE,
        OnboardingStep::TIME, OnboardingStep::BEACON,
        OnboardingStep::USB, OnboardingStep::WELCOME, OnboardingStep::DONE,
    };
    OnboardingStep s = OnboardingStep::PROMPT;
    for (OnboardingStep expected : kExpected) {
        TEST_ASSERT_EQUAL(static_cast<int>(expected), static_cast<int>(s));
        s = nextOnboardingStep(s, false);
    }
}

void test_clock_by_hand_only_without_wifi(void) {
    TEST_ASSERT_EQUAL(static_cast<int>(OnboardingStep::BEACON),
                      static_cast<int>(nextOnboardingStep(OnboardingStep::WIFI, true)));
    TEST_ASSERT_EQUAL(static_cast<int>(OnboardingStep::DATE),
                      static_cast<int>(nextOnboardingStep(OnboardingStep::WIFI, false)));
    TEST_ASSERT_EQUAL(static_cast<int>(OnboardingStep::BEACON),
                      static_cast<int>(nextOnboardingStep(OnboardingStep::TIME, false)));
}

void test_every_run_ends(void) {
    TEST_ASSERT_EQUAL(10, stepsToDone(false));
    TEST_ASSERT_EQUAL(8, stepsToDone(true));
    TEST_ASSERT_EQUAL(static_cast<int>(OnboardingStep::DONE),
                      static_cast<int>(nextOnboardingStep(OnboardingStep::DONE, false)));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_order_without_wifi);
    RUN_TEST(test_clock_by_hand_only_without_wifi);
    RUN_TEST(test_every_run_ends);
    return UNITY_END();
}
