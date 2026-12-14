/**
 * \file
 * \brief Host unit test for the JSON pre-parse scans (cdc_core/JsonScan.h).
 *
 * Contract: text nested deeper than kMaxJsonDepth is rejected before any
 * recursive parser sees it, brackets inside strings do not count, and the
 * top-level key lookup returns the quoted value token without recursion.
 */

#include "cdc_core/JsonScan.h"

#include <cstring>
#include <string>
#include <unity.h>

using cdc::core::findTopLevelString;
using cdc::core::JsonSpan;
using cdc::core::jsonDepthWithinLimit;
using cdc::core::kMaxJsonDepth;

void setUp(void) {}
void tearDown(void) {}

static bool depthOk(const std::string& s) {
    return jsonDepthWithinLimit(s.data(), s.size());
}

static std::string nestedArrays(std::size_t levels) {
    return "{\"k\":" + std::string(levels - 1, '[') + std::string(levels - 1, ']') + "}";
}

static std::string spanText(const JsonSpan& v) {
    return v.data ? std::string(v.data, v.size) : std::string();
}

static void test_400_levels_rejected(void) {
    TEST_ASSERT_FALSE(depthOk(nestedArrays(400)));
}

static void test_limit_is_exact(void) {
    TEST_ASSERT_TRUE(depthOk(nestedArrays(kMaxJsonDepth)));
    TEST_ASSERT_FALSE(depthOk(nestedArrays(kMaxJsonDepth + 1)));
}

static void test_real_formats_accepted(void) {
    TEST_ASSERT_TRUE(depthOk("{\"core.save\":\"Speichern\"}"));
    TEST_ASSERT_TRUE(depthOk(
        "{\"modules\":{\"password\":{\"entries\":[{\"title\":\"a\"}]}},\"system\":{\"wifi\":{}}}"));
    TEST_ASSERT_TRUE(depthOk(
        "{\"i18n\":{\"strings\":{\"save\":{\"en\":\"Save\"}}}}"));
}

static void test_brackets_in_strings_ignored(void) {
    const std::string deepString = "{\"k\":\"" + std::string(400, '[') + "\"}";
    TEST_ASSERT_TRUE(depthOk(deepString));
    const std::string escapedQuote = "{\"k\":\"\\\"" + std::string(400, '{') + "\"}";
    TEST_ASSERT_TRUE(depthOk(escapedQuote));
}

static void test_unterminated_string_after_deep_prefix(void) {
    const std::string s = std::string(kMaxJsonDepth + 1, '[') + "\"";
    TEST_ASSERT_FALSE(depthOk(s));
}

static void test_find_top_level_string(void) {
    const std::string s =
        " { \"a\" : {\"core.lang_name\":\"no\"}, \"b\":[1,\"}\",[2]],"
        " \"core.lang_name\" : \"Fran\\u00e7ais\" , \"z\":\"y\"}";
    TEST_ASSERT_EQUAL_STRING("\"Fran\\u00e7ais\"",
                             spanText(findTopLevelString(s.data(), s.size(), "core.lang_name")).c_str());
}

static void test_find_rejects_missing_and_non_string(void) {
    const std::string missing = "{\"core.lang\":\"x\"}";
    TEST_ASSERT_NULL(findTopLevelString(missing.data(), missing.size(), "core.lang_name").data);
    const std::string nonString = "{\"core.lang_name\":[\"x\"]}";
    TEST_ASSERT_NULL(findTopLevelString(nonString.data(), nonString.size(), "core.lang_name").data);
    const std::string notObject = "[\"core.lang_name\",\"x\"]";
    TEST_ASSERT_NULL(findTopLevelString(notObject.data(), notObject.size(), "core.lang_name").data);
    const std::string truncated = "{\"a\":\"x\",\"core.lang_na";
    TEST_ASSERT_NULL(findTopLevelString(truncated.data(), truncated.size(), "core.lang_name").data);
}

static void test_find_skips_deep_values(void) {
    const std::string s = "{\"x\":" + std::string(400, '[') + std::string(400, ']') +
                          ",\"core.lang_name\":\"Deutsch\"}";
    TEST_ASSERT_EQUAL_STRING("\"Deutsch\"",
                             spanText(findTopLevelString(s.data(), s.size(), "core.lang_name")).c_str());
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_400_levels_rejected);
    RUN_TEST(test_limit_is_exact);
    RUN_TEST(test_real_formats_accepted);
    RUN_TEST(test_brackets_in_strings_ignored);
    RUN_TEST(test_unterminated_string_after_deep_prefix);
    RUN_TEST(test_find_top_level_string);
    RUN_TEST(test_find_rejects_missing_and_non_string);
    RUN_TEST(test_find_skips_deep_values);
    return UNITY_END();
}
