/**
 * \file
 * \brief Host unit test for render::pickFontThatFits: text is measured on one
 *        line, so text wider than the budget never fits a font, and the
 *        display's text-wrap setting is restored. render::drawFooterBar keeps
 *        the key hint whole and cuts a prefix that does not fit beside it.
 *        render::drawWrapped wraps a long message over lines without losing
 *        text and marks text past its last line with an ellipsis.
 *        Includes the real implementation and Adafruit-GFX.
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

using cdc::ui::render::drawFooterBar;
using cdc::ui::render::drawWrapped;
using cdc::ui::render::pickFontThatFits;

namespace {
constexpr int16_t kPanelWidth = 296;
constexpr int16_t kPanelHeight = 128;
constexpr int kFooterTextX = 4;  ///< Footer text start, px.
constexpr int kCharWidth = 6;    ///< Built-in font at text size 1, px.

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

/** \brief Panel that records the bytes written as text. */
class RecordingPanel : public Gdey029T94 {
public:
    RecordingPanel() : Gdey029T94(kPanelWidth, kPanelHeight) {}
    size_t write(uint8_t c) override {
        text.push_back(static_cast<char>(c));
        return 1;
    }
    std::string text;
};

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

static void test_footer_fitting_prefix_is_whole(void) {
    RecordingPanel panel;
    drawFooterBar(&panel, kPanelWidth, kPanelHeight, "3/10  ", "[Y] OK [N] Back", true);
    TEST_ASSERT_EQUAL_STRING("3/10  [Y] OK [N] Back", panel.text.c_str());
}

static void test_footer_gap_after_prefix_without_trailing_space(void) {
    RecordingPanel panel;
    drawFooterBar(&panel, kPanelWidth, kPanelHeight, "qa_img.png", "[Y] Zoom [N] Back", true);
    TEST_ASSERT_EQUAL_STRING("qa_img.png  [Y] Zoom [N] Back", panel.text.c_str());
}

static void test_footer_cuts_long_prefix_and_keeps_hint(void) {
    RecordingPanel panel;
    const std::string url = "https://example.org/" + std::string(60, 'a');
    const char* hint = "[Y] Links [3] Menu [N] Back";
    drawFooterBar(&panel, kPanelWidth, kPanelHeight, url.c_str(), hint, true);
    const size_t room = (kPanelWidth - kFooterTextX) / kCharWidth;
    TEST_ASSERT_EQUAL_size_t(room, panel.text.size());
    const std::string tail = std::string("..  ") + hint;
    TEST_ASSERT_EQUAL_STRING(tail.c_str(), panel.text.substr(panel.text.size() - tail.size()).c_str());
    TEST_ASSERT_EQUAL(0, panel.text.compare(0, 8, url, 0, 8));
}

static void test_footer_drops_prefix_without_room(void) {
    RecordingPanel panel;
    const std::string hint(46, 'H');
    drawFooterBar(&panel, kPanelWidth, kPanelHeight, "prefix", hint.c_str(), true);
    TEST_ASSERT_EQUAL_STRING(hint.c_str(), panel.text.c_str());
}

namespace {
constexpr int kWrapWidth = 152;  ///< Toast text column beside an icon, px.
constexpr int kWrapLineHeight = 10;
const char kLongMessage[] =
    "HTTP 403: The requested model is not available for your account. "
    "Check the API key and the model name in the plugin settings.";

/** \brief `text` without its spaces. */
std::string withoutSpaces(const std::string& text) {
    std::string out;
    for (char c : text) {
        if (c != ' ') out.push_back(c);
    }
    return out;
}
}  // namespace

static void test_wrap_keeps_whole_long_message(void) {
    const int maxLines = 20;
    const int lines = drawWrapped(nullptr, kLongMessage, 0, 0, kWrapWidth, kWrapLineHeight, maxLines);
    const int cols = kWrapWidth / kCharWidth;
    TEST_ASSERT_GREATER_OR_EQUAL(static_cast<int>((sizeof(kLongMessage) - 1 + cols - 1) / cols), lines);
    TEST_ASSERT_LESS_THAN(maxLines, lines);

    RecordingPanel panel;
    TEST_ASSERT_EQUAL(lines, drawWrapped(&panel, kLongMessage, 0, 0, kWrapWidth, kWrapLineHeight, maxLines));
    TEST_ASSERT_EQUAL_STRING(withoutSpaces(kLongMessage).c_str(), withoutSpaces(panel.text).c_str());
}

static void test_wrap_marks_text_past_the_last_line(void) {
    RecordingPanel panel;
    const int lines = drawWrapped(&panel, kLongMessage, 0, 0, kWrapWidth, kWrapLineHeight, 2);
    TEST_ASSERT_GREATER_THAN(2, lines);
    TEST_ASSERT_EQUAL_STRING("...", panel.text.substr(panel.text.size() - 3).c_str());
}

static void test_wrap_column_below_one_glyph_draws_nothing(void) {
    RecordingPanel panel;
    TEST_ASSERT_EQUAL(0, drawWrapped(&panel, kLongMessage, 0, 0, kCharWidth - 1, kWrapLineHeight, 4));
    TEST_ASSERT_TRUE(panel.text.empty());
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_too_wide_text_skips_the_large_font);
    RUN_TEST(test_longest_name_falls_back_to_the_smallest_font);
    RUN_TEST(test_fitting_text_keeps_the_large_font);
    RUN_TEST(test_wrap_setting_is_restored);
    RUN_TEST(test_footer_fitting_prefix_is_whole);
    RUN_TEST(test_footer_gap_after_prefix_without_trailing_space);
    RUN_TEST(test_footer_cuts_long_prefix_and_keeps_hint);
    RUN_TEST(test_footer_drops_prefix_without_room);
    RUN_TEST(test_wrap_keeps_whole_long_message);
    RUN_TEST(test_wrap_marks_text_past_the_last_line);
    RUN_TEST(test_wrap_column_below_one_glyph_draws_nothing);
    return UNITY_END();
}
