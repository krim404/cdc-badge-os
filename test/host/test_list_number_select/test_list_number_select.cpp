// Host unit tests for ListView in list navigation NUMBERS:
//   - each digit selects at once: "1" selects entry 1, then "2" entry 12;
//     "1", "0" selects entry 10
//   - 0 with no number typed pages forward, long 0 back, both wrapping around
//   - the typed number ends by itself once n * 10 > count (25 entries: "3"
//     ends, "2" waits); with 9 entries or fewer every 0 pages
//   - an invalid number is announced ("No entry 13") and keeps the typed number
//   - N clears a typed number, a second N goes back; long 3 opens the context
//     menu, short 3 is a digit; Y opens the entry and ends the number
//   - a long 1, 2, 4, 6-9 is the digit; long 5 stays free for the global repeat
//   - a digit that selects the entry already selected has its FOCUS announced
//     again
//   - the footer shows the running input, else the numbers hint, which names
//     the context menu when the list has one
//   - in list navigation SCROLL the keys keep their meaning
//   - the number column is as wide as the digits of the entry count
//   - the up and down arrows of an external keyboard step the selection and
//     end a typed number; in list navigation SCROLL the list leaves them to
//     their keypad keys
// Compiles components/cdc_views/src/ListView.cpp and NumberEntry.cpp against
// the host shims; the view stack, the display, the drawing helpers and
// the description are stubbed here. Run with: pio test -e native

#include <unity.h>

int g_lockDepth = 0;

#include "../../../components/cdc_views/src/ListView.cpp"
#include "../fakes/NumberEntrySupport.h"

void log_write(log_level_t, const char*, const char*, ...) {}

namespace cdc::hal {
IDisplay* getDisplayInstance() { return nullptr; }
}  // namespace cdc::hal

namespace cdc::ui {
ViewStack& ViewStack::instance() {
    static ViewStack stack;
    return stack;
}
void ViewStack::push(IView*, void*) {}
void IView::describe(IDescribeSink&, DescribeDetail) const {}
void ListView::describe(IDescribeSink&, DescribeDetail) const {}
void ListView::describeList(IDescribeSink&, DescribeDetail) const {}
int countBubbleWidth(uint16_t) { return 0; }
void drawCountBubble(Adafruit_GFX*, int16_t, int16_t, uint16_t, bool) {}

namespace render {
void drawHeaderLeft(Gdey029T94*, const char*, int, int, uint16_t, int) {}
void drawFooterBar(Gdey029T94*, uint16_t, uint16_t, const char*, const char*, bool) {}
void drawScrollIndicator(Gdey029T94*, int, int, int, uint16_t, uint16_t, uint16_t) {}
void printText(Adafruit_GFX*, const char*) {}
void printTruncated(Adafruit_GFX*, const char*, int) {}
int drawEntryNumber(Adafruit_GFX*, int x, int, uint16_t, uint16_t) { return x; }
}  // namespace render
}  // namespace cdc::ui

using namespace cdc::ui;

namespace {

constexpr uint16_t kMaxItems = 100;
constexpr const char* kHintWithMenu = "[1-9] No. [0] Page [hold 3] Menu [Y] OK [N] Back";
ListItem s_items[kMaxItems];
ListView s_list;
int s_selected = -1;
int s_menuOpened = -1;

void onSelect(uint16_t index, void*) { s_selected = index; }
void onMenu(uint16_t index, void*) { s_menuOpened = index; }

/** \brief Shows a list of \p count entries, the first selected. */
void showList(uint16_t count) {
    for (uint16_t i = 0; i < kMaxItems; ++i) s_items[i] = {"Entry"};
    s_list.init("List", s_items, count);
    s_list.setOnSelect(onSelect);
    s_list.setOnMenu(onMenu);
}

/** \brief Presses \p keys one after the other. */
void press(const char* keys) {
    for (; *keys; ++keys) TEST_ASSERT_EQUAL(InputResult::CONSUMED, s_list.onKey(*keys));
}

/** \brief Number of the selected entry, 1-based. */
unsigned selected() { return s_list.getSelection() + 1u; }

}  // namespace

void setUp() {
    g_listNav = ListNav::NUMBERS;
    g_announced.clear();
    s_selected = -1;
    s_menuOpened = -1;
    showList(25);
}

void tearDown() {}

void test_each_digit_selects_its_prefix() {
    press("1");
    TEST_ASSERT_EQUAL_UINT(1, selected());
    TEST_ASSERT_EQUAL_STRING("No. 1_", s_list.getFooterHint());
    press("2");
    TEST_ASSERT_EQUAL_UINT(12, selected());
}

void test_zero_after_a_digit_is_a_digit() {
    press("10");
    TEST_ASSERT_EQUAL_UINT(10, selected());
    press("20");
    TEST_ASSERT_EQUAL_UINT(20, selected());
}

void test_leading_zero_pages_forward_and_wraps() {
    showList(10);
    press("0");
    TEST_ASSERT_EQUAL_UINT(5, selected());
    press("0");
    TEST_ASSERT_EQUAL_UINT(9, selected());
    press("0");
    TEST_ASSERT_EQUAL_UINT(1, selected());
}

void test_long_zero_pages_back_and_wraps() {
    showList(10);
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, s_list.onLongPress('0'));
    TEST_ASSERT_EQUAL_UINT(9, selected());
    s_list.onLongPress('0');
    TEST_ASSERT_EQUAL_UINT(5, selected());
    s_list.onLongPress('0');
    TEST_ASSERT_EQUAL_UINT(1, selected());
}

void test_number_ends_when_no_longer_one_fits() {
    press("3");
    TEST_ASSERT_EQUAL_UINT(3, selected());
    TEST_ASSERT_EQUAL_STRING(kHintWithMenu, s_list.getFooterHint());
    press("0");
    TEST_ASSERT_EQUAL_UINT(5, selected());
    press("2");
    TEST_ASSERT_EQUAL_STRING("No. 2_", s_list.getFooterHint());
    press("5");
    TEST_ASSERT_EQUAL_UINT(25, selected());
}

void test_short_list_ends_every_digit() {
    showList(9);
    press("1");
    TEST_ASSERT_EQUAL_UINT(1, selected());
    press("0");
    TEST_ASSERT_EQUAL_UINT(5, selected());
    press("9");
    TEST_ASSERT_EQUAL_UINT(9, selected());
}

void test_invalid_number_is_announced_and_keeps_the_typed_number() {
    showList(12);
    press("1");
    press("3");
    TEST_ASSERT_EQUAL_STRING("No entry 13", g_announced.c_str());
    TEST_ASSERT_EQUAL_STRING("No entry 13", s_list.getFooterHint());
    TEST_ASSERT_EQUAL_UINT(1, selected());
    press("2");
    TEST_ASSERT_EQUAL_UINT(12, selected());

    showList(5);
    press("7");
    TEST_ASSERT_EQUAL_STRING("No entry 7", g_announced.c_str());
    TEST_ASSERT_EQUAL_UINT(1, selected());
}

void test_n_clears_the_number_then_goes_back() {
    press("2");
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, s_list.onKey(KEY_NO));
    TEST_ASSERT_EQUAL_UINT(2, selected());
    TEST_ASSERT_EQUAL_STRING(kHintWithMenu, s_list.getFooterHint());
    TEST_ASSERT_EQUAL(InputResult::REQUEST_POP, s_list.onKey(KEY_NO));
}

void test_long_three_opens_the_menu_and_short_three_is_a_digit() {
    press("3");
    TEST_ASSERT_EQUAL_INT(-1, s_menuOpened);
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, s_list.onLongPress(KEY_MENU));
    TEST_ASSERT_EQUAL_INT(2, s_menuOpened);
}

void test_y_opens_the_entry_and_ends_the_number() {
    press("1");
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, s_list.onKey(KEY_YES));
    TEST_ASSERT_EQUAL_INT(0, s_selected);
    press("2");
    TEST_ASSERT_EQUAL_UINT(2, selected());
}

void test_long_digits_count_as_digits() {
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, s_list.onLongPress('1'));
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, s_list.onLongPress('2'));
    TEST_ASSERT_EQUAL_UINT(12, selected());
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, s_list.onLongPress(KEY_DOWN));
    TEST_ASSERT_EQUAL_UINT(8, selected());
    TEST_ASSERT_EQUAL(InputResult::IGNORED, s_list.onLongPress('5'));
    TEST_ASSERT_EQUAL_UINT(8, selected());
}

void test_selecting_the_selected_entry_announces_it() {
    g_focusRepeats = 0;
    press("3");
    TEST_ASSERT_EQUAL(0, g_focusRepeats);
    s_list.setSelection(0);
    press("1");
    TEST_ASSERT_EQUAL(1, g_focusRepeats);
}

void test_hint_without_menu_leaves_the_menu_out() {
    s_list.setOnMenu(nullptr);
    TEST_ASSERT_EQUAL_STRING("[1-9] No. [0] Page [Y] OK [N] Back", s_list.getFooterHint());
    TEST_ASSERT_EQUAL(InputResult::IGNORED, s_list.onLongPress(KEY_MENU));
}

void test_scroll_mode_keeps_the_keys() {
    g_listNav = ListNav::SCROLL;
    showList(25);
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, s_list.onKey(KEY_DOWN));
    TEST_ASSERT_EQUAL_UINT(2, selected());
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, s_list.onKey(KEY_UP));
    TEST_ASSERT_EQUAL_UINT(1, selected());
    TEST_ASSERT_EQUAL(InputResult::IGNORED, s_list.onKey('1'));
    TEST_ASSERT_EQUAL(InputResult::IGNORED, s_list.onKey('0'));
    TEST_ASSERT_EQUAL(InputResult::IGNORED, s_list.onLongPress('0'));
    TEST_ASSERT_EQUAL(InputResult::IGNORED, s_list.onLongPress('1'));
    TEST_ASSERT_EQUAL_UINT(1, selected());
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, s_list.onLongPress(KEY_DOWN));
    TEST_ASSERT_EQUAL_UINT(25, selected());
    s_list.onLongPress(KEY_UP);
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, s_list.onKey(KEY_MENU));
    TEST_ASSERT_EQUAL_INT(0, s_menuOpened);
    TEST_ASSERT_EQUAL_STRING("[Y] OK [N] Back", s_list.getFooterHint());
}

void test_number_column_width_follows_the_entry_count() {
    TEST_ASSERT_EQUAL_UINT8(1, render::numberColumnDigits(9));
    TEST_ASSERT_EQUAL_UINT8(2, render::numberColumnDigits(10));
    TEST_ASSERT_EQUAL_UINT8(3, render::numberColumnDigits(100));
    TEST_ASSERT_EQUAL_INT(BUILTIN_GLYPH_W + render::ENTRY_NUMBER_GAP, render::numberColumnWidth(9));
    TEST_ASSERT_EQUAL_INT(BUILTIN_GLYPH_W, render::numberColumnWidth(10) - render::numberColumnWidth(9));
    TEST_ASSERT_EQUAL_INT(BUILTIN_GLYPH_W, render::numberColumnWidth(100) - render::numberColumnWidth(99));
}

void test_arrows_step_and_end_the_number() {
    KeyboardEvent down;
    down.kind = KeyboardEvent::Kind::DOWN;
    KeyboardEvent up;
    up.kind = KeyboardEvent::Kind::UP;
    press("2");
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, s_list.onKeyboard(down));
    TEST_ASSERT_EQUAL_UINT(3, selected());
    press("5");
    TEST_ASSERT_EQUAL_UINT(5, selected());
    s_list.setSelection(0);
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, s_list.onKeyboard(up));
    TEST_ASSERT_EQUAL_UINT(25, selected());
    g_listNav = ListNav::SCROLL;
    TEST_ASSERT_EQUAL(InputResult::IGNORED, s_list.onKeyboard(down));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_each_digit_selects_its_prefix);
    RUN_TEST(test_zero_after_a_digit_is_a_digit);
    RUN_TEST(test_leading_zero_pages_forward_and_wraps);
    RUN_TEST(test_long_zero_pages_back_and_wraps);
    RUN_TEST(test_number_ends_when_no_longer_one_fits);
    RUN_TEST(test_short_list_ends_every_digit);
    RUN_TEST(test_invalid_number_is_announced_and_keeps_the_typed_number);
    RUN_TEST(test_n_clears_the_number_then_goes_back);
    RUN_TEST(test_long_three_opens_the_menu_and_short_three_is_a_digit);
    RUN_TEST(test_y_opens_the_entry_and_ends_the_number);
    RUN_TEST(test_long_digits_count_as_digits);
    RUN_TEST(test_selecting_the_selected_entry_announces_it);
    RUN_TEST(test_hint_without_menu_leaves_the_menu_out);
    RUN_TEST(test_scroll_mode_keeps_the_keys);
    RUN_TEST(test_number_column_width_follows_the_entry_count);
    RUN_TEST(test_arrows_step_and_end_the_number);
    return UNITY_END();
}
