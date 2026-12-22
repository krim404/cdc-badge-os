/**
 * \file
 * \brief Host unit test for the Bluetooth links of the speech output
 *        (cdc_ui/A11ySetting.h linkNeeds()).
 *
 * BLE needs the BLE console; KBD needs the BLE keyboard only while no USB
 * keyboard types; speech output off needs no link.
 */

#include "cdc_ui/A11ySetting.h"

#include <unity.h>

using namespace cdc::ui::a11y;

void setUp() {}
void tearDown() {}

static void test_off_needs_no_link() {
    TEST_ASSERT_EQUAL_UINT8(0, linkNeeds(false, OUT_USB | OUT_BLE | OUT_KBD, false));
    TEST_ASSERT_EQUAL_UINT8(0, linkNeeds(false, OUT_BLE, true));
}

static void test_usb_needs_no_link() {
    TEST_ASSERT_EQUAL_UINT8(0, linkNeeds(true, OUT_USB, false));
}

static void test_ble_needs_console() {
    TEST_ASSERT_EQUAL_UINT8(LINK_NUS, linkNeeds(true, OUT_BLE, false));
    TEST_ASSERT_EQUAL_UINT8(LINK_NUS, linkNeeds(true, OUT_USB | OUT_BLE, true));
}

static void test_kbd_needs_ble_keyboard_without_usb_keyboard() {
    TEST_ASSERT_EQUAL_UINT8(LINK_HID, linkNeeds(true, OUT_KBD, false));
    TEST_ASSERT_EQUAL_UINT8(0, linkNeeds(true, OUT_KBD, true));
}

static void test_ble_and_kbd() {
    TEST_ASSERT_EQUAL_UINT8(LINK_NUS | LINK_HID, linkNeeds(true, OUT_BLE | OUT_KBD, false));
    TEST_ASSERT_EQUAL_UINT8(LINK_NUS, linkNeeds(true, OUT_BLE | OUT_KBD, true));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_off_needs_no_link);
    RUN_TEST(test_usb_needs_no_link);
    RUN_TEST(test_ble_needs_console);
    RUN_TEST(test_kbd_needs_ble_keyboard_without_usb_keyboard);
    RUN_TEST(test_ble_and_kbd);
    return UNITY_END();
}
