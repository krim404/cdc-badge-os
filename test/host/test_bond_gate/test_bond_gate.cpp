// Host unit tests for the bond gate (cdc_hal/BondGate.h), which decides whether
// the keys of a BLE pairing may be stored:
//   - a record is admitted only while a pairing the user accepted completes
//   - an acceptance counts for one pairing on its own connection
//   - a refused link stays refused until it drops, whatever it pairs later
//   - a link refused or encrypted as a badge never counts as a host
// Run with: pio test -e native

#include <unity.h>

#include "cdc_hal/BondGate.h"

namespace {

constexpr uint16_t kConnA = 3;
constexpr uint16_t kConnB = 7;
constexpr uint8_t kPublic = 0;
constexpr uint8_t kRandom = 1;
constexpr uint8_t kPeer[6] = {1, 2, 3, 4, 5, 6};

cdc::hal::BondGate<2> g_gate;

bool admit(bool acceptable = true) { return g_gate.admit(acceptable, kPeer, kPublic); }

}  // namespace

void setUp() {
    g_gate.clear();
    g_gate.open(0, kConnA, true);
    g_gate.open(1, kConnB, false);
}

void tearDown() {}

static void test_accepted_pairing_is_admitted_once() {
    TEST_ASSERT_FALSE(admit());  // no pairing completes
    g_gate.setAccepted(kConnA, true);
    g_gate.begin(kConnA);
    TEST_ASSERT_EQUAL(0, g_gate.completing());
    TEST_ASSERT_TRUE(admit());
    TEST_ASSERT_TRUE(admit());
    TEST_ASSERT_FALSE(g_gate.end(kConnA));
    TEST_ASSERT_TRUE(g_gate.mayBeHost(kConnA));

    g_gate.begin(kConnA);
    TEST_ASSERT_FALSE(admit());
}

static void test_acceptance_belongs_to_its_connection() {
    g_gate.setAccepted(kConnA, true);
    g_gate.begin(kConnB);
    TEST_ASSERT_FALSE(admit());
    TEST_ASSERT_TRUE(g_gate.end(kConnB));
    TEST_ASSERT_FALSE(g_gate.isTrusted(kConnB));
    TEST_ASSERT_TRUE(g_gate.isTrusted(kConnA));
    TEST_ASSERT_TRUE(g_gate.isAccepted(kConnA));
}

static void test_refusal_lasts_until_the_link_drops() {
    g_gate.setAccepted(kConnA, true);
    g_gate.begin(kConnA);
    TEST_ASSERT_FALSE(admit(false));
    TEST_ASSERT_FALSE(admit());
    TEST_ASSERT_TRUE(g_gate.end(kConnA));
    TEST_ASSERT_TRUE(g_gate.isRefusedPeer(kPeer, kPublic));
    TEST_ASSERT_FALSE(g_gate.isRefusedPeer(kPeer, kRandom));
    TEST_ASSERT_FALSE(g_gate.mayBeHost(kConnA));

    g_gate.close(0);
    TEST_ASSERT_FALSE(g_gate.isRefusedPeer(kPeer, kPublic));
    g_gate.open(0, kConnA, true);
    TEST_ASSERT_TRUE(g_gate.mayBeHost(kConnA));
}

static void test_badge_link_is_no_host() {
    g_gate.noteBadge(kConnA);
    TEST_ASSERT_FALSE(g_gate.mayBeHost(kConnA));
    TEST_ASSERT_TRUE(g_gate.isTrusted(kConnA));
    constexpr uint16_t kUnknown = 9;
    TEST_ASSERT_FALSE(g_gate.mayBeHost(kUnknown));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_accepted_pairing_is_admitted_once);
    RUN_TEST(test_acceptance_belongs_to_its_connection);
    RUN_TEST(test_refusal_lasts_until_the_link_drops);
    RUN_TEST(test_badge_link_is_no_host);
    return UNITY_END();
}
