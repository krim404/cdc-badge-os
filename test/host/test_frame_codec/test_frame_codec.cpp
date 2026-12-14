/**
 * \file
 * \brief Host unit test for the DBG SCREEN frame conversion.
 *
 * Direct unit test: compiles components/agent_debug/src/FrameCodec.cpp on the
 * host. The physical buffer is filled with the same index and mask arithmetic
 * as Gdey029T94::drawPixel() at rotation 1 (components/CalEPD,
 * models/goodisplay/gdey029T94.cpp).
 */

#include "../../../components/agent_debug/src/FrameCodec.cpp"

#include <cstring>
#include <unity.h>

using namespace cdc::agent_debug;

void setUp(void) {}
void tearDown(void) {}

static constexpr int kPanelWidth = 128;   // GDEY029T94_WIDTH
static constexpr uint8_t kAllWhite = 0xFF;

static uint8_t s_phys[kFrameBytes];
static uint8_t s_out[kFrameBytes];

/// Mirror of Gdey029T94::drawPixel() for rotation 1 in mono mode.
static void panelDrawPixel(int x, int y, bool white) {
    const int px = kPanelWidth - y - 1;
    const int py = x;
    const int i = px / 8 + py * kPanelWidth / 8;
    const uint8_t mask = static_cast<uint8_t>(1 << (7 - px % 8));
    if (white) s_phys[i] |= mask;
    else       s_phys[i] &= static_cast<uint8_t>(0xFF ^ mask);
}

static bool wirePixelWhite(int x, int y) {
    return (s_out[y * kFrameStride + x / 8] & (0x80 >> (x % 8))) != 0;
}

static void test_geometry(void) {
    TEST_ASSERT_EQUAL_UINT16(37, kFrameStride);
    TEST_ASSERT_EQUAL_size_t(4736, kFrameBytes);
}

static void test_polarity(void) {
    memset(s_phys, kAllWhite, sizeof(s_phys));
    toLogical(s_phys, s_out);
    for (size_t i = 0; i < kFrameBytes; ++i) TEST_ASSERT_EQUAL_HEX8(kAllWhite, s_out[i]);

    memset(s_phys, 0, sizeof(s_phys));
    toLogical(s_phys, s_out);
    for (size_t i = 0; i < kFrameBytes; ++i) TEST_ASSERT_EQUAL_HEX8(0, s_out[i]);
}

/// One black pixel on white lands on exactly that wire pixel.
static void checkSinglePixel(int x, int y) {
    memset(s_phys, kAllWhite, sizeof(s_phys));
    panelDrawPixel(x, y, false);
    toLogical(s_phys, s_out);
    int black = 0;
    for (int yy = 0; yy < kFrameHeight; ++yy) {
        for (int xx = 0; xx < kFrameWidth; ++xx) {
            if (!wirePixelWhite(xx, yy)) {
                ++black;
                TEST_ASSERT_EQUAL_INT(x, xx);
                TEST_ASSERT_EQUAL_INT(y, yy);
            }
        }
    }
    TEST_ASSERT_EQUAL_INT(1, black);
}

static void test_corners_and_inner_pixel(void) {
    checkSinglePixel(0, 0);
    checkSinglePixel(kFrameWidth - 1, 0);
    checkSinglePixel(0, kFrameHeight - 1);
    checkSinglePixel(kFrameWidth - 1, kFrameHeight - 1);
    checkSinglePixel(100, 37);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_geometry);
    RUN_TEST(test_polarity);
    RUN_TEST(test_corners_and_inner_pixel);
    return UNITY_END();
}
