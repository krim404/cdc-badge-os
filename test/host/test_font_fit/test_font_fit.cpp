/**
 * \file
 * \brief Host unit test for render::pickFontThatFits: text is measured on one
 *        line, so text wider than the budget never fits a font, and the
 *        display's text-wrap setting is restored. Includes the real
 *        implementation and Adafruit-GFX.
 */

#include "../../../components/cdc_core/src/Cp437.cpp"
#include "../../../components/cdc_views/src/RenderHelpers.cpp"
// Adafruit_GFX.cpp defines min/max macros, so it follows the files using std::min
// and every standard header that declares a min() member (<limits> through <cmath>).
#include <cmath>
#include <string>
#include "../../../components/Adafruit-GFX/Adafruit_GFX.cpp"
#include "../../../components/Adafruit-GFX/Print.cpp"
#include "../../../components/Adafruit-GFX/WString.cpp"
#include "../../../components/Adafruit-GFX/srdlib_noniso.c"

// newlib provides these on the badge; the host C library does not.
extern "C" char* itoa(int value, char* s, int radix) { return ltoa(value, s, radix); }
extern "C" char* utoa(unsigned int value, char* s, int radix) { return ultoa(value, s, radix); }
#include "../../../components/Adafruit-GFX/Fonts/FreeMonoBold12pt7b.h"
#include "../../../components/Adafruit-GFX/Fonts/FreeMonoBold9pt7b.h"

#include <unity.h>

using cdc::ui::render::pickFontThatFits;

namespace {
constexpr int16_t kPanelWidth = 296;
constexpr int16_t kPanelHeight = 128;

const GFXfont* const kFonts[] = {&FreeMonoBold12pt7b, &FreeMonoBold9pt7b, nullptr};
constexpr size_t kFontCount = sizeof(kFonts) / sizeof(kFonts[0]);

/** \brief One-line width of `text` in `font`. */
uint16_t widthOf(Gdey029T94& gfx, const char* text, const GFXfont* font) {
    gfx.setFont(font);
    gfx.setTextWrap(false);
    int16_t x1 = 0, y1 = 0;
    uint16_t w = 0, h = 0;
    gfx.getTextBounds(text, 0, 0, &x1, &y1, &w, &h);
    return w;
}

/** \brief Height of `text` in `font` with the display's current wrap setting. */
uint16_t heightOf(Gdey029T94& gfx, const char* text, const GFXfont* font) {
    gfx.setFont(font);
    int16_t x1 = 0, y1 = 0;
    uint16_t w = 0, h = 0;
    gfx.getTextBounds(text, 0, 0, &x1, &y1, &w, &h);
    return h;
}
}  // namespace

void setUp(void) {}
void tearDown(void) {}

static void test_too_wide_text_skips_the_large_font(void) {
    Gdey029T94 gfx(kPanelWidth, kPanelHeight);
    const char* text = "Maximilian Mustermann-Lang";
    TEST_ASSERT_GREATER_THAN(kPanelWidth, widthOf(gfx, text, &FreeMonoBold12pt7b));
    TEST_ASSERT_LESS_OR_EQUAL(kPanelWidth, widthOf(gfx, text, &FreeMonoBold9pt7b));

    gfx.setTextWrap(true);
    TEST_ASSERT_EQUAL_PTR(&FreeMonoBold9pt7b,
                          pickFontThatFits(&gfx, text, kPanelWidth, kFonts, kFontCount, true));
    TEST_ASSERT_EQUAL_PTR(&FreeMonoBold9pt7b,
                          pickFontThatFits(&gfx, text, kPanelWidth, kFonts, kFontCount, false));
}

static void test_longest_name_falls_back_to_the_smallest_font(void) {
    Gdey029T94 gfx(kPanelWidth, kPanelHeight);
    const std::string name(64, 'W');
    gfx.setTextWrap(true);
    TEST_ASSERT_EQUAL_PTR(nullptr,
                          pickFontThatFits(&gfx, name.c_str(), kPanelWidth, kFonts, kFontCount, true));
}

static void test_fitting_text_keeps_the_large_font(void) {
    Gdey029T94 gfx(kPanelWidth, kPanelHeight);
    gfx.setTextWrap(true);
    TEST_ASSERT_EQUAL_PTR(&FreeMonoBold12pt7b,
                          pickFontThatFits(&gfx, "Alice", kPanelWidth, kFonts, kFontCount, true));
}

static void test_wrap_setting_is_restored(void) {
    Gdey029T94 gfx(kPanelWidth, kPanelHeight);
    const std::string name(40, 'W');
    gfx.setTextWrap(true);
    const uint16_t wrapped = heightOf(gfx, name.c_str(), &FreeMonoBold9pt7b);
    (void)pickFontThatFits(&gfx, name.c_str(), kPanelWidth, kFonts, kFontCount, true);
    TEST_ASSERT_EQUAL_UINT16(wrapped, heightOf(gfx, name.c_str(), &FreeMonoBold9pt7b));

    gfx.setTextWrap(false);
    const uint16_t oneLine = heightOf(gfx, name.c_str(), &FreeMonoBold9pt7b);
    TEST_ASSERT_LESS_THAN(wrapped, oneLine);
    (void)pickFontThatFits(&gfx, name.c_str(), kPanelWidth, kFonts, kFontCount, true);
    TEST_ASSERT_EQUAL_UINT16(oneLine, heightOf(gfx, name.c_str(), &FreeMonoBold9pt7b));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_too_wide_text_skips_the_large_font);
    RUN_TEST(test_longest_name_falls_back_to_the_smallest_font);
    RUN_TEST(test_fitting_text_keeps_the_large_font);
    RUN_TEST(test_wrap_setting_is_restored);
    return UNITY_END();
}
