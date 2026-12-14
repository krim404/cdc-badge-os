// Host unit tests for the USB endpoint budget helper:
//   - usb_ep_budget_fits: per-direction accounting against the ESP32-S3
//     silicon limits (4 non-control IN, 6 non-control OUT endpoints)
// Run with: pio test -e native

#include <unity.h>

#include "../../../components/usb_badge/include/usb_badge/usb_endpoint_budget.h"

// Per-interface endpoint costs as allocated by build_config_descriptor().
static constexpr usb_ep_usage_t kCdc = {USB_EP_BUDGET_CDC_IN, USB_EP_BUDGET_CDC_OUT};
static constexpr usb_ep_usage_t kHidInOut = {1, 1};   // FIDO2
static constexpr usb_ep_usage_t kHidInOnly = {1, 0};  // Keyboard
static constexpr usb_ep_usage_t kCcid = {1, 1};       // GPG smartcard

static usb_ep_usage_t add(usb_ep_usage_t a, usb_ep_usage_t b) {
    return {static_cast<uint8_t>(a.in_eps + b.in_eps),
            static_cast<uint8_t>(a.out_eps + b.out_eps)};
}

void setUp() {}
void tearDown() {}

// --- baseline sets ---

void test_full_badge_set_fits_exactly() {
    // CDC + FIDO2 + CCID = 4 IN / 3 OUT: exactly at the IN limit.
    usb_ep_usage_t used = add(add(kCdc, kHidInOut), kCcid);
    TEST_ASSERT_EQUAL_UINT8(USB_EP_BUDGET_MAX_IN, used.in_eps);
    TEST_ASSERT_TRUE(usb_ep_budget_fits(used, {0, 0}));
}

// --- IN direction is the bottleneck ---

void test_keyboard_on_full_set_rejected() {
    // A 4th IN consumer must be rejected even though OUT still has slack.
    usb_ep_usage_t used = add(add(kCdc, kHidInOut), kCcid);
    TEST_ASSERT_FALSE(usb_ep_budget_fits(used, kHidInOnly));
}

// --- OUT direction bound ---

void test_out_limit_enforced() {
    TEST_ASSERT_FALSE(usb_ep_budget_fits({0, USB_EP_BUDGET_MAX_OUT}, {0, 1}));
    TEST_ASSERT_TRUE(usb_ep_budget_fits({0, USB_EP_BUDGET_MAX_OUT - 1}, {0, 1}));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_full_badge_set_fits_exactly);
    RUN_TEST(test_keyboard_on_full_set_rejected);
    RUN_TEST(test_out_limit_enforced);
    return UNITY_END();
}
