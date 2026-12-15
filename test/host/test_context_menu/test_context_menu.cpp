// Host unit tests for ContextMenuView navigation:
//   - 2/8 move the selection with wrap-around
//   - long 2 selects the first item, long 8 the last; short keys go on from
//     there
//   - other long presses and an empty menu leave the keys free
// Compiles components/cdc_views/src/ContextMenuView.cpp against the
// neighbouring `freertos/` and `goodisplay/` shims; the view stack, the
// display and the drawing helpers are stubbed here.
// Run with: pio test -e native

#include <unity.h>

int g_lockDepth = 0;

#include "../../../components/cdc_views/src/ContextMenuView.cpp"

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
void ViewStack::hideModal() {}

namespace render {
void drawDialogFrame(Gdey029T94*, int, int, int, int) {}
void printText(Adafruit_GFX*, const char*) {}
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

void setUp() { s_menu.init("Menu", kMenu, kItems); }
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

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_short_keys_wrap_around);
    RUN_TEST(test_long_down_selects_last_item);
    RUN_TEST(test_long_up_selects_first_item);
    RUN_TEST(test_other_long_presses_stay_free);
    RUN_TEST(test_empty_menu_ignores_long_presses);
    return UNITY_END();
}
