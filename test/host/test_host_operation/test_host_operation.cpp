/**
 * \file
 * \brief Host unit test for the host request tracker of the inactivity auto-lock.
 *
 * Covers `HostOperation`: only a request that began at or before the due time
 * holds the auto-lock, its end releases it, a request that begins later never
 * holds it, either source holds it, and the comparison survives the wrap of
 * the millisecond clock.
 * Run with: pio test -e native
 */

#include <unity.h>

#include "cdc_core/HostOperation.h"

using cdc::core::HostOperation;
using Source = HostOperation::Source;

static constexpr uint32_t T0 = 100000;
static constexpr uint32_t DUE = T0 + 5000;

void setUp(void) {}

void tearDown(void) {
    HostOperation::end(Source::Ccid);
    HostOperation::end(Source::Fido2);
}

static void test_idle_never_holds(void) {
    TEST_ASSERT_FALSE(HostOperation::runningSince(DUE));
}

static void test_request_running_at_due_holds_until_end(void) {
    HostOperation::begin(Source::Ccid, T0);
    TEST_ASSERT_TRUE(HostOperation::runningSince(DUE));
    HostOperation::end(Source::Ccid);
    TEST_ASSERT_FALSE(HostOperation::runningSince(DUE));
}

static void test_request_started_at_due_holds(void) {
    HostOperation::begin(Source::Fido2, DUE);
    TEST_ASSERT_TRUE(HostOperation::runningSince(DUE));
}

static void test_later_request_does_not_extend(void) {
    HostOperation::begin(Source::Ccid, T0);
    HostOperation::end(Source::Ccid);
    HostOperation::begin(Source::Ccid, DUE + 1);
    TEST_ASSERT_FALSE(HostOperation::runningSince(DUE));
}

static void test_either_source_holds(void) {
    HostOperation::begin(Source::Ccid, DUE + 1);
    HostOperation::begin(Source::Fido2, T0);
    TEST_ASSERT_TRUE(HostOperation::runningSince(DUE));
    HostOperation::end(Source::Fido2);
    TEST_ASSERT_FALSE(HostOperation::runningSince(DUE));
}

static void test_clock_wrap(void) {
    const uint32_t start = UINT32_MAX - 10;
    const uint32_t due = start + 20;  // wrapped past zero
    HostOperation::begin(Source::Ccid, start);
    TEST_ASSERT_TRUE(HostOperation::runningSince(due));
    HostOperation::end(Source::Ccid);
    HostOperation::begin(Source::Ccid, due + 1);
    TEST_ASSERT_FALSE(HostOperation::runningSince(due));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_idle_never_holds);
    RUN_TEST(test_request_running_at_due_holds_until_end);
    RUN_TEST(test_request_started_at_due_holds);
    RUN_TEST(test_later_request_does_not_extend);
    RUN_TEST(test_either_source_holds);
    RUN_TEST(test_clock_wrap);
    return UNITY_END();
}
