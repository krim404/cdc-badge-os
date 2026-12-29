/**
 * \file
 * \brief Host test of the split between advertising PDU and scan response
 *        (cdc_hal/AdvPayloadPlan.h).
 *
 * Contracts:
 * - The first 128-bit UUID is always in the advertising PDU, also next to the
 *   BLE keyboard's appearance and 16-bit UUID or a second 128-bit service.
 * - A short name goes into the advertising PDU, a longer one does not.
 * - The planned fields never exceed the payload of the PDU.
 */

#include "cdc_hal/AdvPayloadPlan.h"

#include <unity.h>

using cdc::hal::ADV_NAME_MAX;
using cdc::hal::ADV_PAYLOAD_MAX;
using cdc::hal::AdvPayloadPlan;
using cdc::hal::planAdvPayload;

void setUp(void) {}
void tearDown(void) {}

static constexpr size_t kBadgeNameLen = 5;  // "Badge"

/// Bytes the planned advertising PDU takes.
static size_t payloadLen(bool appearance, uint8_t num16, size_t nameLen, const AdvPayloadPlan& p) {
    return 3u + (appearance ? 4u : 0u) + (num16 ? 2u + 2u * num16 : 0u) +
           (p.primary128 ? 2u + 16u * p.primary128 : 0u) + (p.name ? 2u + nameLen : 0u) + (p.txPower ? 3u : 0u);
}

static void test_beacon_alone_carries_its_short_name(void) {
    const AdvPayloadPlan p = planAdvPayload(false, 0, 1, kBadgeNameLen);
    TEST_ASSERT_EQUAL(1, p.primary128);
    TEST_ASSERT_TRUE(p.name);
}

static void test_beacon_stays_primary_next_to_keyboard_and_serial(void) {
    TEST_ASSERT_EQUAL(1, planAdvPayload(true, 1, 1, kBadgeNameLen).primary128);
    TEST_ASSERT_EQUAL(1, planAdvPayload(false, 0, 2, kBadgeNameLen).primary128);
    TEST_ASSERT_EQUAL(1, planAdvPayload(true, 1, 2, kBadgeNameLen).primary128);
}

static void test_long_name_leaves_the_pdu(void) {
    TEST_ASSERT_FALSE(planAdvPayload(false, 0, 1, ADV_NAME_MAX).name);
}

static void test_never_exceeds_the_pdu(void) {
    for (int appearance = 0; appearance < 2; ++appearance) {
        for (uint8_t n16 = 0; n16 <= 4; ++n16) {
            for (uint8_t n128 = 0; n128 <= 4; ++n128) {
                for (size_t name = 0; name <= ADV_NAME_MAX; ++name) {
                    const AdvPayloadPlan p = planAdvPayload(appearance != 0, n16, n128, name);
                    TEST_ASSERT_TRUE(p.primary128 <= n128);
                    TEST_ASSERT_TRUE(payloadLen(appearance != 0, n16, name, p) <= ADV_PAYLOAD_MAX);
                }
            }
        }
    }
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_beacon_alone_carries_its_short_name);
    RUN_TEST(test_beacon_stays_primary_next_to_keyboard_and_serial);
    RUN_TEST(test_long_name_leaves_the_pdu);
    RUN_TEST(test_never_exceeds_the_pdu);
    return UNITY_END();
}
