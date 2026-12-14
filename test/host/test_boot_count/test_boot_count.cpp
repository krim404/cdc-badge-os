/**
 * \file
 * \brief Host unit test for the boot counter of the crash-loop escape.
 *
 * Direct unit test: compiles components/agent_debug/src/BootCount.cpp on the
 * host.
 */

#include "../../../components/agent_debug/src/BootCount.cpp"

#include <unity.h>

#include <cstring>

namespace ad = cdc::agent_debug;
using ad::BootCountStore;
using ad::BootFail;

/** \brief Compares two BootFail values. */
#define TEST_ASSERT_FAIL(expected, actual) \
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(expected), static_cast<uint8_t>(actual))

void setUp(void) {}
void tearDown(void) {}

/** \brief Runs one boot that never reaches the main loop; returns the escape decision. */
static bool failedBoot(BootCountStore& s) {
    return ad::bootCountStart(s);
}

/** \brief Runs one boot that reaches the main loop; returns the armed failure. */
static BootFail goodBoot(BootCountStore& s) {
    TEST_ASSERT_FALSE(ad::bootCountStart(s));
    return ad::bootCountReached(s);
}

static void test_garbage_store_is_recreated(void) {
    BootCountStore s;
    memset(&s, 0xA5, sizeof(s));
    TEST_ASSERT_FALSE(ad::bootCountStart(s));
    TEST_ASSERT_EQUAL_HEX32(ad::kBootCountMagic, s.magic);
    TEST_ASSERT_EQUAL_UINT8(1, s.failed);
    TEST_ASSERT_EQUAL_UINT8(0, s.armed);
}

static void test_out_of_range_fields_are_recreated(void) {
    BootCountStore s = {ad::kBootCountMagic, ad::kMaxFailedBoots + 1, 0};
    TEST_ASSERT_FALSE(ad::bootCountStart(s));
    TEST_ASSERT_EQUAL_UINT8(1, s.failed);

    s = {ad::kBootCountMagic, 0, static_cast<uint8_t>(BootFail::Hang) + 1};
    TEST_ASSERT_FALSE(ad::bootCountStart(s));
    TEST_ASSERT_EQUAL_UINT8(0, s.armed);
}

static void test_good_boots_never_escape(void) {
    BootCountStore s = {};
    for (int i = 0; i < 10; ++i) {
        TEST_ASSERT_FAIL(BootFail::None, goodBoot(s));
        TEST_ASSERT_EQUAL_UINT8(0, s.failed);
    }
}

static void test_escape_after_max_failed_boots(void) {
    BootCountStore s = {};
    for (uint8_t i = 0; i < ad::kMaxFailedBoots; ++i) {
        TEST_ASSERT_FALSE(failedBoot(s));
    }
    TEST_ASSERT_TRUE(failedBoot(s));
    TEST_ASSERT_EQUAL_HEX32(ad::kBootCountMagic, s.magic);
    TEST_ASSERT_EQUAL_UINT8(0, s.failed);

    // The boot after the download mode counts from the start again.
    TEST_ASSERT_FALSE(failedBoot(s));
    TEST_ASSERT_EQUAL_UINT8(1, s.failed);
}

static void test_good_boot_resets_the_count(void) {
    BootCountStore s = {};
    for (uint8_t i = 0; i + 1 < ad::kMaxFailedBoots; ++i) {
        TEST_ASSERT_FALSE(failedBoot(s));
    }
    TEST_ASSERT_FAIL(BootFail::None, goodBoot(s));
    for (uint8_t i = 0; i < ad::kMaxFailedBoots; ++i) {
        TEST_ASSERT_FALSE(failedBoot(s));
    }
    TEST_ASSERT_TRUE(failedBoot(s));
}

static void test_armed_failure_repeats_until_the_escape_clears_it(void) {
    BootCountStore s = {};
    TEST_ASSERT_FAIL(BootFail::None, goodBoot(s));
    s.armed = static_cast<uint8_t>(BootFail::Panic);

    for (uint8_t i = 0; i < ad::kMaxFailedBoots; ++i) {
        TEST_ASSERT_FAIL(BootFail::Panic, goodBoot(s));
        TEST_ASSERT_EQUAL_UINT8(i + 1, s.failed);
    }
    TEST_ASSERT_TRUE(ad::bootCountStart(s));
    TEST_ASSERT_EQUAL_UINT8(0, s.armed);
    TEST_ASSERT_FAIL(BootFail::None, goodBoot(s));
}

static void test_disarmed_failure_lets_the_boot_count_as_good(void) {
    BootCountStore s = {};
    TEST_ASSERT_FAIL(BootFail::None, goodBoot(s));
    s.armed = static_cast<uint8_t>(BootFail::Hang);
    TEST_ASSERT_FAIL(BootFail::Hang, goodBoot(s));
    s.armed = static_cast<uint8_t>(BootFail::None);
    TEST_ASSERT_FAIL(BootFail::None, goodBoot(s));
    TEST_ASSERT_EQUAL_UINT8(0, s.failed);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_garbage_store_is_recreated);
    RUN_TEST(test_out_of_range_fields_are_recreated);
    RUN_TEST(test_good_boots_never_escape);
    RUN_TEST(test_escape_after_max_failed_boots);
    RUN_TEST(test_good_boot_resets_the_count);
    RUN_TEST(test_armed_failure_repeats_until_the_escape_clears_it);
    RUN_TEST(test_disarmed_failure_lets_the_boot_count_as_good);
    return UNITY_END();
}
