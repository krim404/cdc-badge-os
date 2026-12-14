/**
 * \file
 * \brief Host unit test for the key specification of DBG KEY and the key
 *        sequence of DBG KEYS.
 *
 * Direct unit test: compiles components/agent_debug/src/KeySpec.cpp on the
 * host.
 */

#include "../../../components/agent_debug/src/KeySpec.cpp"

#include <string>
#include <unity.h>

using namespace cdc::agent_debug;
using cdc::hal::Key;

void setUp(void) {}
void tearDown(void) {}

static void test_single_long_hold_and_chord(void) {
    KeySpec spec{};
    TEST_ASSERT_TRUE(parseKeySpec("5", spec));
    TEST_ASSERT_EQUAL_UINT8(1, spec.count);
    TEST_ASSERT_EQUAL_CHAR('5', static_cast<char>(spec.keys[0]));
    TEST_ASSERT_EQUAL_UINT32(kTapHoldMs, spec.holdMs);

    TEST_ASSERT_TRUE(parseKeySpec("y:L", spec));
    TEST_ASSERT_EQUAL_CHAR('Y', static_cast<char>(spec.keys[0]));
    TEST_ASSERT_EQUAL_UINT32(kLongHoldMs, spec.holdMs);

    TEST_ASSERT_TRUE(parseKeySpec("5:99999", spec));
    TEST_ASSERT_EQUAL_UINT32(kMaxHoldMs, spec.holdMs);

    TEST_ASSERT_TRUE(parseKeySpec("N+Y", spec));
    TEST_ASSERT_EQUAL_UINT8(2, spec.count);
    TEST_ASSERT_EQUAL_UINT32(kChordHoldMs, spec.holdMs);
}

static void test_invalid_specs(void) {
    KeySpec spec{};
    const char* const invalid[] = {"", "X", "5+5", "1+2+3", "5:", "5:10", "5:L2", "5 ", nullptr};
    for (const char* const* text = invalid; *text; ++text) {
        TEST_ASSERT_FALSE_MESSAGE(parseKeySpec(*text, spec), *text);
    }
    TEST_ASSERT_FALSE(parseKeySpec(nullptr, spec));
}

static void test_sequence_with_waits(void) {
    KeySpec steps[kMaxKeySteps];
    uint8_t count = 0;
    TEST_ASSERT_TRUE(parseKeySequence("4 4 ~2300 4:L N+Y", steps, kMaxKeySteps, count));
    TEST_ASSERT_EQUAL_UINT8(5, count);
    TEST_ASSERT_EQUAL_UINT8(1, steps[0].count);
    TEST_ASSERT_EQUAL_UINT8(0, steps[2].count);
    TEST_ASSERT_EQUAL_UINT32(2300, steps[2].holdMs);
    TEST_ASSERT_EQUAL_UINT32(kLongHoldMs, steps[3].holdMs);
    TEST_ASSERT_EQUAL_UINT8(2, steps[4].count);
}

static void test_invalid_sequences(void) {
    KeySpec steps[kMaxKeySteps];
    uint8_t count = 0;
    const char* const invalid[] = {"", " 4", "4 ", "4  4", "~0", "~10001", "~", "~5x",
                                   "4 X", "4:L:L", "1234567890123456", nullptr};
    for (const char* const* text = invalid; *text; ++text) {
        TEST_ASSERT_FALSE_MESSAGE(parseKeySequence(*text, steps, kMaxKeySteps, count), *text);
    }
    TEST_ASSERT_FALSE(parseKeySequence(nullptr, steps, kMaxKeySteps, count));
}

static void test_sequence_capacity(void) {
    KeySpec steps[kMaxKeySteps];
    uint8_t count = 0;
    std::string text = "1";
    for (uint8_t i = 1; i < kMaxKeySteps; ++i) text += " 1";
    TEST_ASSERT_TRUE(parseKeySequence(text.c_str(), steps, kMaxKeySteps, count));
    TEST_ASSERT_EQUAL_UINT8(kMaxKeySteps, count);
    text += " 1";
    TEST_ASSERT_FALSE(parseKeySequence(text.c_str(), steps, kMaxKeySteps, count));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_single_long_hold_and_chord);
    RUN_TEST(test_invalid_specs);
    RUN_TEST(test_sequence_with_waits);
    RUN_TEST(test_invalid_sequences);
    RUN_TEST(test_sequence_capacity);
    return UNITY_END();
}
