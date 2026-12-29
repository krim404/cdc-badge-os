// Host unit tests for the strip read-back comparison: wire order green, red,
// blue (white 0), most significant bit first, wrong and missing bits.
// Run with: pio test -e native

#include <unity.h>

#include "../../../components/agent_debug/src/StripReadback.h"

#include <vector>

using namespace cdc::agent_debug;

static constexpr uint32_t ZERO = 3, ONE = 9;

void setUp() {}
void tearDown() {}

static std::vector<uint32_t> symbols(const std::vector<uint8_t>& wire) {
    std::vector<uint32_t> out;
    for (uint8_t byte : wire) {
        for (int bit = 7; bit >= 0; --bit) {
            const uint32_t high = (byte >> bit) & 1 ? ONE : ZERO;
            out.push_back(high | 1u << 15 | (12 - high) << 16);
        }
    }
    return out;
}

static const uint8_t RGB[] = {0x81, 0x42, 0x24, 0x01, 0x80, 0xFF};

static void test_right_frames() {
    const auto grb = symbols({0x42, 0x81, 0x24, 0x80, 0x01, 0xFF});
    StripReadback r = compareStrip(grb.data(), grb.size(), RGB, 2, false);
    TEST_ASSERT_EQUAL(0, r.wrongBits);
    TEST_ASSERT_EQUAL(48, r.firstWrong);

    const auto grbw = symbols({0x42, 0x81, 0x24, 0, 0x80, 0x01, 0xFF, 0});
    r = compareStrip(grbw.data(), grbw.size(), RGB, 2, true);
    TEST_ASSERT_EQUAL(0, r.wrongBits);
    TEST_ASSERT_EQUAL(64, r.firstWrong);
}

static void test_wrong_bits_are_counted_from_the_first() {
    auto grb = symbols({0x42, 0x81, 0x24, 0x80, 0x01, 0xFF});
    grb[25] = ONE;
    grb[47] = ZERO;
    const StripReadback r = compareStrip(grb.data(), grb.size(), RGB, 2, false);
    TEST_ASSERT_EQUAL(2, r.wrongBits);
    TEST_ASSERT_EQUAL(25, r.firstWrong);
}

static void test_missing_bits_are_wrong() {
    const auto grb = symbols({0x42, 0x81, 0x24});
    const StripReadback r = compareStrip(grb.data(), grb.size(), RGB, 2, false);
    TEST_ASSERT_EQUAL(24, r.wrongBits);
    TEST_ASSERT_EQUAL(24, r.firstWrong);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_right_frames);
    RUN_TEST(test_wrong_bits_are_counted_from_the_first);
    RUN_TEST(test_missing_bits_are_wrong);
    return UNITY_END();
}
