/**
 * \file
 * \brief Host unit test for the language code filter (cdc_ui/LanguageCode.h).
 *
 * Contract: a language code is accepted only if it matches `[a-z]{2,8}`; it
 * becomes part of a file path and an NVS value.
 */

#include "cdc_ui/LanguageCode.h"

#include <unity.h>

using cdc::ui::isValidLanguageCode;

void setUp(void) {}
void tearDown(void) {}

static void test_accepts_lower_case_2_to_8(void) {
    TEST_ASSERT_TRUE(isValidLanguageCode("en"));
    TEST_ASSERT_TRUE(isValidLanguageCode("de"));
    TEST_ASSERT_TRUE(isValidLanguageCode("klingon"));
    TEST_ASSERT_TRUE(isValidLanguageCode("abcdefgh"));
}

static void test_rejects_length(void) {
    TEST_ASSERT_FALSE(isValidLanguageCode(nullptr));
    TEST_ASSERT_FALSE(isValidLanguageCode(""));
    TEST_ASSERT_FALSE(isValidLanguageCode("d"));
    TEST_ASSERT_FALSE(isValidLanguageCode("abcdefghi"));
}

static void test_rejects_other_characters(void) {
    TEST_ASSERT_FALSE(isValidLanguageCode("DE"));
    TEST_ASSERT_FALSE(isValidLanguageCode("de-at"));
    TEST_ASSERT_FALSE(isValidLanguageCode("../de"));
    TEST_ASSERT_FALSE(isValidLanguageCode("de/x"));
    TEST_ASSERT_FALSE(isValidLanguageCode("d1"));
    TEST_ASSERT_FALSE(isValidLanguageCode("de "));
    TEST_ASSERT_FALSE(isValidLanguageCode("d\xc3\xa9"));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_accepts_lower_case_2_to_8);
    RUN_TEST(test_rejects_length);
    RUN_TEST(test_rejects_other_characters);
    return UNITY_END();
}
