/**
 * \file
 * \brief Host test of the bond store decision (cdc_hal/BondStorePolicy.h) with
 *        the real BondGate and KnownBadgeTable.
 *
 * A model of the controller runs whole pairings: connect, mark, answer of the
 * user, the two security records the stack writes and the end of the link.
 *
 * Contracts:
 * - A link marked as a badge pairing never creates or changes a host bond:
 *   not when the peer sends an identity key or another identity address, not
 *   when the mark is gone and not when the roles are swapped.
 * - Neither does it count as a host, during the link or after a reconnect, a
 *   transfer or a Bluetooth restart.
 * - Such a pairing leaves a known badge only after a transfer succeeded.
 * - An accepted pairing on an unmarked link still bonds a host; one that was
 *   not accepted or not authenticated is stored nowhere.
 */

#include <unity.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <vector>

#include "cdc_hal/BondGate.h"
#include "cdc_hal/BondStorePolicy.h"
#include "cdc_hal/KnownBadgeTable.h"

namespace {

using cdc::hal::BondTarget;

struct Sec {
    uint8_t key;
};
constexpr size_t kLinks = 2;
using Gate = cdc::hal::BondGate<kLinks>;
using Badges = cdc::hal::KnownBadgeTable<Sec, 4, kLinks>;

struct Addr {
    std::array<uint8_t, 6> v;
    uint8_t type;
    bool operator==(const Addr& o) const { return v == o.v && type == o.type; }
};
constexpr uint8_t kPublic = 0;
constexpr uint8_t kRandom = 1;
const Addr kPrivate = {{0x11, 0x22, 0x33, 0x44, 0x55, 0x66}, kRandom};   ///< Resolvable private address
const Addr kIdentity = {{0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6}, kPublic};  ///< Its identity address
const Addr kBadge = {{0xB1, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6}, kPublic};

constexpr size_t kSlot = 0;
constexpr uint16_t kConn = 1;

/// Stores and link state of a badge.
struct Model {
    Gate gate;
    std::unique_ptr<Badges> badges = std::make_unique<Badges>();
    std::vector<Addr> hosts;

    bool hostBonded(const Addr& a) const { return std::find(hosts.begin(), hosts.end(), a) != hosts.end(); }

    void connect(bool incoming) { gate.open(kSlot, kConn, incoming); }
    void mark(const Addr& a) {
        gate.noteBadge(kConn);
        badges->markPairing(kSlot, a.v.data(), a.type);
    }
    void drop() {
        gate.close(kSlot);
        badges->unmarkPairing(kSlot);
    }

    /// A pairing completes: the stack writes the own, then the peer record.
    /// \return false if the link is refused.
    bool pair(const Addr& claimed, bool identityKey, bool accepted = true, bool authenticated = true) {
        gate.setAccepted(kConn, accepted);
        gate.begin(kConn);
        for (const bool our : {true, false}) {
            const BondTarget target = cdc::hal::routeBond(
                gate, *badges,
                {claimed.v.data(), claimed.type, authenticated, !our && identityKey, our && hostBonded(claimed), false});
            if (target == BondTarget::HOST) {
                if (!hostBonded(claimed)) hosts.push_back(claimed);
            } else if (target == BondTarget::KNOWN_BADGE) {
                badges->writeSec(our ? Badges::SecKind::OUR : Badges::SecKind::PEER, kSlot, Sec{1});
            }
        }
        return !gate.end(kConn);
    }
    bool commit(const Addr& a) { return badges->commit(a.v.data(), a.type, "Peer", 0).slot >= 0; }

    /// Bluetooth restarts: links and marks end, committed badges and hosts stay.
    void restart() {
        drop();
        gate.clear();
    }
};

std::unique_ptr<Model> m;

void assertNoHost() {
    TEST_ASSERT_EQUAL(0, m->hosts.size());
    TEST_ASSERT_FALSE(m->gate.mayBeHost(kConn));
}

}  // namespace

void setUp() { m = std::make_unique<Model>(); }
void tearDown() {}

static void test_badge_pairing_leaves_a_known_badge_only() {
    for (const bool incoming : {true, false}) {
        setUp();
        m->connect(incoming);
        m->mark(kBadge);
        TEST_ASSERT_TRUE(m->pair(kBadge, false));
        assertNoHost();
        TEST_ASSERT_TRUE(m->commit(kBadge));
        m->restart();
        TEST_ASSERT_EQUAL(0, m->hosts.size());
        TEST_ASSERT_TRUE(m->badges->isBadge(kBadge.v.data(), kBadge.type));
    }
}

static void test_transfer_with_a_private_address_leaves_no_host() {
    // The peer sends first, later the badge sends to it.
    for (const bool incoming : {true, false}) {
        m->connect(incoming);
        m->mark(kPrivate);
        TEST_ASSERT_TRUE(m->pair(kPrivate, false));
        assertNoHost();
        m->drop();
        TEST_ASSERT_FALSE(m->badges->isBadge(kPrivate.v.data(), kPrivate.type));
    }
    m->restart();
    TEST_ASSERT_EQUAL(0, m->hosts.size());
}

static void test_identity_key_on_a_badge_link_is_refused() {
    m->connect(true);
    m->mark(kPrivate);
    TEST_ASSERT_FALSE(m->pair(kPrivate, true));
    assertNoHost();
    TEST_ASSERT_FALSE(m->commit(kPrivate));
}

static void test_identity_address_on_a_badge_link_is_refused() {
    for (const bool incoming : {true, false}) {
        for (const bool key : {true, false}) {
            setUp();
            m->connect(incoming);
            m->mark(kPrivate);
            TEST_ASSERT_FALSE(m->pair(kIdentity, key));
            assertNoHost();
            // The refused link gets no second chance.
            TEST_ASSERT_FALSE(m->pair(kPrivate, false));
            assertNoHost();
            TEST_ASSERT_FALSE(m->commit(kIdentity));
            TEST_ASSERT_FALSE(m->commit(kPrivate));
        }
    }
}

static void test_lost_mark_does_not_open_the_host_store() {
    m->connect(true);
    m->mark(kPrivate);
    m->badges->unmarkPairing(kSlot);
    TEST_ASSERT_FALSE(m->pair(kPrivate, false));
    assertNoHost();
}

static void test_badge_link_leaves_an_existing_host_bond_alone() {
    m->hosts.push_back(kIdentity);
    m->connect(true);
    m->mark(kPrivate);
    TEST_ASSERT_FALSE(m->pair(kIdentity, true));
    TEST_ASSERT_EQUAL(1, m->hosts.size());
    TEST_ASSERT_FALSE(m->gate.mayBeHost(kConn));
}

static void test_reused_slot_starts_clean() {
    m->connect(true);
    m->mark(kPrivate);
    m->drop();
    m->connect(true);
    TEST_ASSERT_TRUE(m->pair(kIdentity, true));
    TEST_ASSERT_TRUE(m->hostBonded(kIdentity));
    TEST_ASSERT_TRUE(m->gate.mayBeHost(kConn));
}

static void test_host_needs_the_user_and_authentication() {
    m->connect(true);
    TEST_ASSERT_FALSE(m->pair(kIdentity, true, false, true));
    m->drop();
    m->connect(true);
    TEST_ASSERT_FALSE(m->pair(kIdentity, true, true, false));
    assertNoHost();
}

static void test_no_record_outside_a_pairing() {
    m->connect(true);
    m->gate.setAccepted(kConn, true);
    TEST_ASSERT_TRUE(cdc::hal::routeBond(m->gate, *m->badges,
                                         {kIdentity.v.data(), kIdentity.type, true, true, false, false}) ==
                     BondTarget::REFUSED);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_badge_pairing_leaves_a_known_badge_only);
    RUN_TEST(test_transfer_with_a_private_address_leaves_no_host);
    RUN_TEST(test_identity_key_on_a_badge_link_is_refused);
    RUN_TEST(test_identity_address_on_a_badge_link_is_refused);
    RUN_TEST(test_lost_mark_does_not_open_the_host_store);
    RUN_TEST(test_badge_link_leaves_an_existing_host_bond_alone);
    RUN_TEST(test_reused_slot_starts_clean);
    RUN_TEST(test_host_needs_the_user_and_authentication);
    RUN_TEST(test_no_record_outside_a_pairing);
    return UNITY_END();
}
