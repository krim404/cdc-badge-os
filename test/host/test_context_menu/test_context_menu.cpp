// Host unit tests for ContextMenuView navigation:
//   - 2/8 move the selection with wrap-around
//   - long 2 selects the first item, long 8 the last; short keys go on from
//     there
//   - other long presses and an empty menu leave the keys free
//   - in list navigation NUMBERS a digit selects its entry, 0 pages forward
//     and long 0 back, both wrapping around; a number past the end is
//     announced and changes nothing; a held digit is the digit; a digit that
//     selects the entry already selected has its FOCUS announced again
//   - in list navigation NUMBERS the up and down arrows of an external
//     keyboard step the selection with wrap-around and end a typed number;
//     other keyboard keys go on as their keypad keys; in SCROLL the menu
//     takes no keyboard key itself
// Compiles components/cdc_views/src/ContextMenuView.cpp against the
// host shims and the neighbouring `goodisplay/` shim; the view stack, the
// display, the drawing helpers and the description are stubbed here.
// Run with: pio test -e native

#include <unity.h>

int g_lockDepth = 0;

#include "../../../components/cdc_views/src/ContextMenuView.cpp"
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
void ViewStack::showModal(IView*) {}
void ViewStack::removeModal(IView*) {}
void IView::describe(IDescribeSink&, DescribeDetail) const {}
void ContextMenuView::describe(IDescribeSink&, DescribeDetail) const {}

namespace render {
void drawDialogFrame(Gdey029T94*, int, int, int, int) {}
void printText(Adafruit_GFX*, const char*) {}
int drawEntryNumber(Adafruit_GFX*, int x, int, uint16_t, uint16_t) { return x; }
}  // namespace render
}  // namespace cdc::ui

using namespace cdc::ui;

namespace {

constexpr uint8_t kItems = 6;
const ContextMenuItem kMenu[kItems] = {
    {"A", nullptr}, {"B", nullptr}, {"C", nullptr},
    {"D", nullptr}, {"E", nullptr}, {"F", nullptr},
};

ContextMenuView s_menu;

}  // namespace

void setUp() {
    g_listNav = ListNav::SCROLL;
    g_announced.clear();
    g_focusRepeats = 0;
    s_menu.init("Menu", kMenu, kItems);
}
void tearDown() {}

void test_short_keys_wrap_around() {
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, s_menu.onKey(KEY_UP));
    TEST_ASSERT_EQUAL_UINT8(kItems - 1, s_menu.getSelection());
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, s_menu.onKey(KEY_DOWN));
    TEST_ASSERT_EQUAL_UINT8(0, s_menu.getSelection());
    s_menu.onKey(KEY_DOWN);
    TEST_ASSERT_EQUAL_UINT8(1, s_menu.getSelection());
}

void test_long_down_selects_last_item() {
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, s_menu.onLongPress(KEY_DOWN));
    TEST_ASSERT_EQUAL_UINT8(kItems - 1, s_menu.getSelection());
    s_menu.onKey(KEY_UP);
    TEST_ASSERT_EQUAL_UINT8(kItems - 2, s_menu.getSelection());
}

void test_long_up_selects_first_item() {
    s_menu.onLongPress(KEY_DOWN);
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, s_menu.onLongPress(KEY_UP));
    TEST_ASSERT_EQUAL_UINT8(0, s_menu.getSelection());
    s_menu.onKey(KEY_DOWN);
    TEST_ASSERT_EQUAL_UINT8(1, s_menu.getSelection());
}

void test_other_long_presses_stay_free() {
    s_menu.onKey(KEY_DOWN);
    TEST_ASSERT_EQUAL(InputResult::IGNORED, s_menu.onLongPress(KEY_YES));
    TEST_ASSERT_EQUAL(InputResult::IGNORED, s_menu.onLongPress('4'));
    TEST_ASSERT_EQUAL_UINT8(1, s_menu.getSelection());
}

void test_empty_menu_ignores_long_presses() {
    s_menu.init("Empty", kMenu, 0);
    TEST_ASSERT_EQUAL(InputResult::IGNORED, s_menu.onLongPress(KEY_DOWN));
    TEST_ASSERT_EQUAL(InputResult::IGNORED, s_menu.onLongPress(KEY_UP));
}

void test_numbers_select_and_page() {
    g_listNav = ListNav::NUMBERS;
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, s_menu.onKey('3'));
    TEST_ASSERT_EQUAL_UINT8(2, s_menu.getSelection());
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, s_menu.onKey('0'));
    TEST_ASSERT_EQUAL_UINT8(4, s_menu.getSelection());
    s_menu.onKey('0');
    TEST_ASSERT_EQUAL_UINT8(0, s_menu.getSelection());
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, s_menu.onLongPress('0'));
    TEST_ASSERT_EQUAL_UINT8(4, s_menu.getSelection());
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, s_menu.onKey('7'));
    TEST_ASSERT_EQUAL_STRING("No entry 7", g_announced.c_str());
    TEST_ASSERT_EQUAL_UINT8(4, s_menu.getSelection());
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, s_menu.onLongPress('2'));
    TEST_ASSERT_EQUAL_UINT8(1, s_menu.getSelection());
    TEST_ASSERT_EQUAL(InputResult::IGNORED, s_menu.onLongPress('5'));
    s_menu.onKey('2');
    TEST_ASSERT_EQUAL(1, g_focusRepeats);
}

/** \brief A keyboard event of \p kind. */
KeyboardEvent keyboard(KeyboardEvent::Kind kind) {
    KeyboardEvent ev;
    ev.kind = kind;
    return ev;
}

void test_arrows_step_in_numbers_mode() {
    const KeyboardEvent up = keyboard(KeyboardEvent::Kind::UP);
    const KeyboardEvent down = keyboard(KeyboardEvent::Kind::DOWN);
    TEST_ASSERT_EQUAL(InputResult::IGNORED, s_menu.onKeyboard(down));
    g_listNav = ListNav::NUMBERS;
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, s_menu.onKeyboard(up));
    TEST_ASSERT_EQUAL_UINT8(kItems - 1, s_menu.getSelection());
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, s_menu.onKeyboard(down));
    TEST_ASSERT_EQUAL_UINT8(0, s_menu.getSelection());
    TEST_ASSERT_EQUAL(InputResult::CONSUMED, s_menu.onKeyboard(down));
    TEST_ASSERT_EQUAL_UINT8(1, s_menu.getSelection());
    KeyboardEvent digit = keyboard(KeyboardEvent::Kind::TEXT);
    digit.text[0] = '2';
    TEST_ASSERT_EQUAL(InputResult::IGNORED, s_menu.onKeyboard(digit));
    TEST_ASSERT_EQUAL(InputResult::IGNORED, s_menu.onKeyboard(keyboard(KeyboardEvent::Kind::ENTER)));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_short_keys_wrap_around);
    RUN_TEST(test_arrows_step_in_numbers_mode);
    RUN_TEST(test_long_down_selects_last_item);
    RUN_TEST(test_long_up_selects_first_item);
    RUN_TEST(test_other_long_presses_stay_free);
    RUN_TEST(test_empty_menu_ignores_long_presses);
    RUN_TEST(test_numbers_select_and_page);
    return UNITY_END();
}
