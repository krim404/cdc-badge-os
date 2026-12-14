// Host unit tests for the BLE pairing request gate (cdc_hal/BlePairingRequest.h):
//   - while one pairing waits for the user, a second request is refused and
//     does not change the waiting one
//   - an answer counts only for the connection and code it was shown with
//   - a connection handle reused after a disconnect does not inherit the answer
//   - a pairing answered once cannot be answered again
//   - the waiting pairing names its connection and no other
// Run with: pio test -e native

#include <unity.h>

#include "cdc_hal/BlePairingRequest.h"

using cdc::hal::BlePairingMethod;
using cdc::hal::BlePairingRequest;

static constexpr uint16_t kOwner = 0;
static constexpr uint16_t kStranger = 1;
static constexpr uint32_t kOwnerCode = 123456;
static constexpr uint32_t kStrangerCode = 654321;

static BlePairingRequest g_req;

void setUp() {
    g_req = BlePairingRequest{};
}

void tearDown() {}

static void test_second_request_refused_while_one_waits() {
    TEST_ASSERT_TRUE(g_req.begin(kOwner, BlePairingMethod::NUMERIC_COMPARISON, kOwnerCode));
    TEST_ASSERT_FALSE(g_req.begin(kStranger, BlePairingMethod::NUMERIC_COMPARISON, kStrangerCode));
    TEST_ASSERT_FALSE(g_req.begin(kOwner, BlePairingMethod::PASSKEY_DISPLAY, kStrangerCode));
    TEST_ASSERT_TRUE(g_req.isPending(kOwner, kOwnerCode));
    TEST_ASSERT_FALSE(g_req.isPending(kStranger, kStrangerCode));
    TEST_ASSERT_EQUAL(BlePairingMethod::NUMERIC_COMPARISON, g_req.take(kOwner, kOwnerCode));
}

static void test_answer_bound_to_connection_and_code() {
    TEST_ASSERT_TRUE(g_req.begin(kOwner, BlePairingMethod::NUMERIC_COMPARISON, kOwnerCode));
    TEST_ASSERT_EQUAL(BlePairingMethod::NONE, g_req.take(kStranger, kOwnerCode));
    TEST_ASSERT_EQUAL(BlePairingMethod::NONE, g_req.take(kOwner, kStrangerCode));
    TEST_ASSERT_TRUE(g_req.isPending(kOwner, kOwnerCode));
    TEST_ASSERT_EQUAL(BlePairingMethod::NUMERIC_COMPARISON, g_req.take(kOwner, kOwnerCode));
}

static void test_reused_handle_does_not_inherit_answer() {
    TEST_ASSERT_TRUE(g_req.begin(kOwner, BlePairingMethod::NUMERIC_COMPARISON, kOwnerCode));
    g_req.end(kOwner);
    TEST_ASSERT_FALSE(g_req.isPending(kOwner, kOwnerCode));
    TEST_ASSERT_TRUE(g_req.begin(kOwner, BlePairingMethod::NUMERIC_COMPARISON, kStrangerCode));
    TEST_ASSERT_EQUAL(BlePairingMethod::NONE, g_req.take(kOwner, kOwnerCode));
    TEST_ASSERT_TRUE(g_req.isPending(kOwner, kStrangerCode));
}

static void test_end_of_other_connection_keeps_request() {
    TEST_ASSERT_TRUE(g_req.begin(kOwner, BlePairingMethod::PASSKEY_DISPLAY, kOwnerCode));
    g_req.end(kStranger);
    TEST_ASSERT_TRUE(g_req.isPending(kOwner, kOwnerCode));
}

static void test_answered_once() {
    TEST_ASSERT_TRUE(g_req.begin(kOwner, BlePairingMethod::PASSKEY_DISPLAY, kOwnerCode));
    TEST_ASSERT_EQUAL(BlePairingMethod::PASSKEY_DISPLAY, g_req.take(kOwner, kOwnerCode));
    TEST_ASSERT_EQUAL(BlePairingMethod::NONE, g_req.take(kOwner, kOwnerCode));
    TEST_ASSERT_TRUE(g_req.begin(kStranger, BlePairingMethod::NUMERIC_COMPARISON, kStrangerCode));
}

static void test_waits_on_names_the_waiting_connection_only() {
    TEST_ASSERT_FALSE(g_req.waitsOn(kOwner));
    TEST_ASSERT_TRUE(g_req.begin(kOwner, BlePairingMethod::NUMERIC_COMPARISON, kOwnerCode));
    TEST_ASSERT_TRUE(g_req.waitsOn(kOwner));
    TEST_ASSERT_FALSE(g_req.waitsOn(kStranger));
    g_req.end(kOwner);
    TEST_ASSERT_FALSE(g_req.waitsOn(kOwner));
}

static void test_no_method_is_no_request() {
    TEST_ASSERT_FALSE(g_req.begin(kOwner, BlePairingMethod::NONE, kOwnerCode));
    TEST_ASSERT_FALSE(g_req.isPending(kOwner, kOwnerCode));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_second_request_refused_while_one_waits);
    RUN_TEST(test_answer_bound_to_connection_and_code);
    RUN_TEST(test_reused_handle_does_not_inherit_answer);
    RUN_TEST(test_end_of_other_connection_keeps_request);
    RUN_TEST(test_answered_once);
    RUN_TEST(test_waits_on_names_the_waiting_connection_only);
    RUN_TEST(test_no_method_is_no_request);
    return UNITY_END();
}
