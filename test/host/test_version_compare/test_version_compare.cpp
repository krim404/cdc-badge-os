/**
 * \file
 * \brief Host unit test for core::compareVersions (cdc_core/VersionCompare.h):
 *        parts compare as numbers, so a part with more digits is larger, and a
 *        missing part counts as 0.
 */

#include "cdc_core/VersionCompare.h"

#include <unity.h>

using cdc::core::compareVersions;

void setUp(void) {}
void tearDown(void) {}

/// \brief \p a orders above \p b, and \p b below \p a.
static void assertNewer(const char* a, const char* b) {
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, compareVersions(a, b), a);
    TEST_ASSERT_EQUAL_INT_MESSAGE(-1, compareVersions(b, a), b);
}

/// \brief \p a and \p b are the same version, in both orders.
static void assertSame(const char* a, const char* b) {
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, compareVersions(a, b), a);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, compareVersions(b, a), b);
}

static void test_multi_digit_parts(void) {
    assertNewer("0.10.0", "0.9.3");
    assertNewer("0.10", "0.9.3");
    assertNewer("0.9.10", "0.9.9");
    assertNewer("0.100.0", "0.99.0");
    assertNewer("1.0.0", "0.99.99");
}

static void test_equal_versions(void) {
    assertSame("0.9.3", "0.9.3");
    assertSame("0.10.0", "0.10.0");
}

static void test_missing_patch_is_zero(void) {
    assertSame("0.9", "0.9.0");
    assertSame("0.10", "0.10.0");
    assertNewer("0.9.1", "0.9");
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_multi_digit_parts);
    RUN_TEST(test_equal_versions);
    RUN_TEST(test_missing_patch_is_zero);
    return UNITY_END();
}
