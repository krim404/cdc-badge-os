/**
 * \file
 * \brief Host unit test for cdc::core::JsonWriter.
 *
 * Direct unit test: compiles the firmware sources JsonWriter.cpp and
 * Cp437.cpp on the host (both depend only on the C++ stdlib).
 */

#include "../../../components/cdc_core/src/Cp437.cpp"
#include "../../../components/cdc_core/src/JsonWriter.cpp"

#include <cstring>
#include <unity.h>

using cdc::core::JsonWriter;

void setUp(void) {}
void tearDown(void) {}

/// Canary value placed behind the writer's buffer.
static constexpr char kCanary = 0x5A;

static void test_object_array_and_commas(void) {
    char buf[128];
    JsonWriter w(buf, sizeof(buf));
    w.beginObject();
    w.key("a");
    w.num(1);
    w.key("list");
    w.beginArray();
    w.str("x");
    w.beginObject();
    w.key("b");
    w.boolean(false);
    w.endObject();
    w.null();
    w.endArray();
    w.key("t");
    w.boolean(true);
    w.endObject();
    TEST_ASSERT_FALSE(w.overflowed());
    TEST_ASSERT_EQUAL_STRING("{\"a\":1,\"list\":[\"x\",{\"b\":false},null],\"t\":true}", w.c_str());
    TEST_ASSERT_EQUAL_size_t(strlen(buf), w.size());
}

static void test_escaping(void) {
    char buf[64];
    JsonWriter w(buf, sizeof(buf));
    w.str("a\"b\\c\n\x01");
    TEST_ASSERT_EQUAL_STRING("\"a\\\"b\\\\c\\u000a\\u0001\"", w.c_str());
}

static void test_null_strings(void) {
    char buf[32];
    JsonWriter w(buf, sizeof(buf));
    w.beginArray();
    w.str(nullptr);
    w.strCp437(nullptr);
    w.endArray();
    TEST_ASSERT_EQUAL_STRING("[null,null]", w.c_str());
}

/// CP437 0x84 is a-umlaut, UTF-8 C3 A4.
static void test_cp437_to_utf8(void) {
    char buf[32];
    JsonWriter w(buf, sizeof(buf));
    w.strCp437("B\x84r");
    TEST_ASSERT_EQUAL_STRING("\"B\xC3\xA4r\"", w.c_str());
}

static void test_numbers(void) {
    char buf[96];
    JsonWriter w(buf, sizeof(buf));
    w.beginArray();
    w.num(0);
    w.num(-42);
    w.num(4294967295LL);
    w.num(INT64_MIN);
    w.endArray();
    TEST_ASSERT_EQUAL_STRING("[0,-42,4294967295,-9223372036854775808]", w.c_str());
}

/// Output beyond the capacity is dropped, flagged and never written.
static void test_overflow_stays_in_bounds(void) {
    char buf[9];
    memset(buf, kCanary, sizeof(buf));
    JsonWriter w(buf, sizeof(buf) - 1);
    w.str("0123456789");
    TEST_ASSERT_TRUE(w.overflowed());
    TEST_ASSERT_EQUAL_CHAR(kCanary, buf[sizeof(buf) - 1]);
    TEST_ASSERT_EQUAL_size_t(strlen(buf), w.size());
    TEST_ASSERT_TRUE(w.size() < sizeof(buf) - 1);
}

static void test_zero_capacity(void) {
    char canary = kCanary;
    JsonWriter w(&canary, 0);
    w.num(1);
    TEST_ASSERT_TRUE(w.overflowed());
    TEST_ASSERT_EQUAL_CHAR(kCanary, canary);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_object_array_and_commas);
    RUN_TEST(test_escaping);
    RUN_TEST(test_null_strings);
    RUN_TEST(test_cp437_to_utf8);
    RUN_TEST(test_numbers);
    RUN_TEST(test_overflow_stays_in_bounds);
    RUN_TEST(test_zero_capacity);
    return UNITY_END();
}
