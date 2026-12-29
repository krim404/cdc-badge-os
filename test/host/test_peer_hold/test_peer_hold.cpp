/**
 * \file
 * \brief Host unit test for the peer list of an open peer view
 *        (cdc_msg/PeerHoldTable.h).
 *
 * Contracts:
 * - A peer stays listed until kPeerHoldMs after its latest sighting, also
 *   across a wrap of the millisecond clock, and leaves after it.
 * - A newer sighting updates name and signal in place; an older one changes
 *   nothing. Peers keep the order they first appeared in.
 * - A full list makes room by replacing the peer seen longest ago.
 * Run with: pio test -e native
 */

#include <unity.h>

#include "cdc_msg/PeerHoldTable.h"

#include <cstdio>
#include <cstring>

using cdc::msg::kPeerHoldCapacity;
using cdc::msg::kPeerHoldMs;
using cdc::msg::PeerHoldTable;
using cdc::msg::PeerInfo;

namespace {

constexpr uint32_t kStartMs = 5000;

PeerInfo peer(uint8_t id, const char* name, int8_t rssi, uint32_t seenMs) {
    PeerInfo p{};
    std::snprintf(p.name, sizeof(p.name), "%s", name);
    p.addr[0] = id;
    p.addrType = 0;
    p.rssi = rssi;
    p.lastSeenMs = seenMs;
    return p;
}

}  // namespace

void setUp(void) {}
void tearDown(void) {}

/// A peer missing from later scans stays until kPeerHoldMs after its packet.
static void test_peer_held_until_age_out(void) {
    PeerHoldTable t;
    t.update(peer(1, "A", -50, kStartMs));
    t.expire(kStartMs + kPeerHoldMs);
    TEST_ASSERT_EQUAL(1, t.count());
    t.expire(kStartMs + kPeerHoldMs + 1);
    TEST_ASSERT_EQUAL(0, t.count());
}

/// Holding works across a wrap of the millisecond clock.
static void test_hold_across_clock_wrap(void) {
    PeerHoldTable t;
    const uint32_t seen = 0xFFFFFF00u;
    t.update(peer(1, "A", -50, seen));
    t.expire(seen + kPeerHoldMs);
    TEST_ASSERT_EQUAL(1, t.count());
    t.expire(seen + kPeerHoldMs + 1);
    TEST_ASSERT_EQUAL(0, t.count());
}

/// A newer sighting updates name and signal; an older one is ignored; order stays.
static void test_update_in_place(void) {
    PeerHoldTable t;
    t.update(peer(1, "A", -50, kStartMs));
    t.update(peer(2, "B", -60, kStartMs));
    t.update(peer(1, "A2", -70, kStartMs + 10));
    t.update(peer(1, "old", -40, kStartMs + 5));
    PeerInfo out[2];
    TEST_ASSERT_EQUAL(2, t.copy(out, 2));
    TEST_ASSERT_EQUAL_STRING("A2", out[0].name);
    TEST_ASSERT_EQUAL(-70, out[0].rssi);
    TEST_ASSERT_EQUAL_STRING("B", out[1].name);
}

/// Expiry keeps the order of the peers that stay.
static void test_expire_keeps_order(void) {
    PeerHoldTable t;
    t.update(peer(1, "A", -50, kStartMs + 100));
    t.update(peer(2, "B", -50, kStartMs));
    t.update(peer(3, "C", -50, kStartMs + 100));
    t.expire(kStartMs + kPeerHoldMs + 50);
    PeerInfo out[3];
    TEST_ASSERT_EQUAL(2, t.copy(out, 3));
    TEST_ASSERT_EQUAL_STRING("A", out[0].name);
    TEST_ASSERT_EQUAL_STRING("C", out[1].name);
}

/// A full list keeps the nearest peers: only a clearly stronger one gets in.
static void test_full_keeps_nearest(void) {
    constexpr int8_t kFar = -80;
    PeerHoldTable t;
    for (uint8_t i = 0; i < kPeerHoldCapacity; ++i) {
        t.update(peer(i, "P", i == 3 ? kFar : -50, kStartMs));
    }
    PeerInfo out[kPeerHoldCapacity];
    t.update(peer(200, "Far", kFar + cdc::msg::kPeerReplaceDb - 1, kStartMs + 200));
    t.copy(out, kPeerHoldCapacity);
    TEST_ASSERT_EQUAL_STRING("P", out[3].name);

    t.update(peer(201, "Near", kFar + cdc::msg::kPeerReplaceDb, kStartMs + 200));
    TEST_ASSERT_EQUAL(kPeerHoldCapacity, t.count());
    t.copy(out, kPeerHoldCapacity);
    TEST_ASSERT_EQUAL_STRING("Near", out[3].name);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_peer_held_until_age_out);
    RUN_TEST(test_hold_across_clock_wrap);
    RUN_TEST(test_update_in_place);
    RUN_TEST(test_expire_keeps_order);
    RUN_TEST(test_full_keeps_nearest);
    return UNITY_END();
}
