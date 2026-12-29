// Host unit tests for the pixel strip frame gate: a changed frame is due at
// once, an unchanged one only after the repeat time, also across the
// wraparound of the millisecond clock.
// Run with: pio test -e native

#include <unity.h>

#include "../../../components/plugin_manager/src/StripFrameGate.h"

using cdc::plugin_manager::StripFrameGate;

static constexpr uint32_t REPEAT = StripFrameGate::REPEAT_MS;

void setUp() {}
void tearDown() {}

static void test_first_frame_is_due() {
    StripFrameGate gate;
    gate.begin(3);
    TEST_ASSERT_TRUE(gate.due(0));
}

static void test_unchanged_frame_waits_for_the_repeat() {
    StripFrameGate gate;
    gate.begin(3);
    gate.set(2, 1, 2, 3);
    gate.sent(1000);
    gate.set(2, 1, 2, 3);
    TEST_ASSERT_FALSE(gate.due(1000 + REPEAT - 1));
    TEST_ASSERT_TRUE(gate.due(1000 + REPEAT));
}

static void test_each_channel_of_each_pixel_counts_as_a_change() {
    const uint8_t frames[][3] = {{9, 2, 3}, {9, 8, 3}, {9, 8, 7}};
    for (uint16_t pixel = 0; pixel < 3; ++pixel) {
        StripFrameGate gate;
        gate.begin(3);
        gate.set(pixel, 1, 2, 3);
        for (const auto& f : frames) {
            gate.sent(0);
            TEST_ASSERT_FALSE(gate.due(1));
            gate.set(pixel, f[0], f[1], f[2]);
            TEST_ASSERT_TRUE(gate.due(1));
        }
    }
}

static void test_clear_makes_the_next_frame_due() {
    StripFrameGate gate;
    gate.begin(2);
    gate.set(1, 5, 5, 5);
    gate.clear();
    gate.sent(10);
    gate.set(1, 0, 0, 0);
    TEST_ASSERT_FALSE(gate.due(11));
    gate.clear();
    TEST_ASSERT_TRUE(gate.due(11));
}

static void test_repeat_across_the_clock_wraparound() {
    StripFrameGate gate;
    gate.begin(1);
    gate.sent(UINT32_MAX - 9);
    TEST_ASSERT_FALSE(gate.due(REPEAT - 11));
    TEST_ASSERT_TRUE(gate.due(REPEAT - 10));
}

static void test_begin_forgets_the_last_strip() {
    StripFrameGate gate;
    gate.begin(1);
    gate.set(0, 7, 7, 7);
    gate.sent(0);
    gate.begin(4);
    TEST_ASSERT_TRUE(gate.due(1));
    for (int i = 0; i < 12; ++i) TEST_ASSERT_EQUAL_UINT8(0, gate.pixels()[i]);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_first_frame_is_due);
    RUN_TEST(test_unchanged_frame_waits_for_the_repeat);
    RUN_TEST(test_each_channel_of_each_pixel_counts_as_a_change);
    RUN_TEST(test_clear_makes_the_next_frame_due);
    RUN_TEST(test_repeat_across_the_clock_wraparound);
    RUN_TEST(test_begin_forgets_the_last_strip);
    return UNITY_END();
}
