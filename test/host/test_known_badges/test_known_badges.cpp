// Host unit tests for the known-badge table (cdc_hal/KnownBadgeTable.h):
//   - only a link with a badge pairing mark takes security records; an
//     address without mark or entry is no badge
//   - a known badge that pairs again keeps its stored key and name until the
//     commit, also when the pairing ends without one
//   - a failed stored key is noted until the next commit
//   - a pending entry ends with its link; a committed one stays and is persisted
//   - a commit needs both security records, keeps the first stored name and
//     takes the newest order
//   - a commit beyond the capacity evicts the known badge with the oldest commit
//   - deleting both records removes the entry; erase() names the slot to erase
//   - a persisted record loads back, a broken one is refused
//   - byRecency() lists the committed entries, most recent first
//   - a sighting counts for the window given, here the 60 minutes of the
//     send picker, and ends with the entry
// Run with: pio test -e native

#include <unity.h>

#include <cstring>
#include <initializer_list>

#include "cdc_hal/KnownBadgeTable.h"

namespace {

/// Stand-in for the stack's security record.
struct Sec {
    uint8_t ltk[16];
};

constexpr size_t kCapacity = 3;
constexpr size_t kPending = 2;
using Table = cdc::hal::KnownBadgeTable<Sec, kCapacity, kPending>;
using Kind = Table::SecKind;

constexpr uint8_t kPublic = 0;
constexpr size_t kLinkA = 0;
constexpr size_t kLinkB = 1;
constexpr int64_t kNowS = 1765700000;

Table g_table;

/// Address whose bytes are all \p b.
struct Addr {
    uint8_t v[6];
};
Addr addr(uint8_t b) {
    Addr a;
    std::memset(a.v, b, sizeof(a.v));
    return a;
}

Sec sec(uint8_t b) {
    Sec s;
    std::memset(s.ltk, b, sizeof(s.ltk));
    return s;
}

/// Pairs \p a over \p link: mark, then both security records.
void pairOver(size_t link, const Addr& a, uint8_t key) {
    g_table.markPairing(link, a.v, kPublic);
    TEST_ASSERT_EQUAL(static_cast<int>(Table::WriteResult::STORED),
                      static_cast<int>(g_table.writeSec(Kind::OUR, link, sec(key))));
    TEST_ASSERT_EQUAL(static_cast<int>(Table::WriteResult::STORED),
                      static_cast<int>(g_table.writeSec(Kind::PEER, link, sec(key))));
}

/// Pairs \p a over link A, commits it and ends the link.
int knownBadge(const Addr& a, const char* name, int64_t nowS = kNowS) {
    pairOver(kLinkA, a, a.v[0]);
    const auto res = g_table.commit(a.v, kPublic, name, nowS);
    TEST_ASSERT_TRUE(res.slot >= 0);
    TEST_ASSERT_FALSE(g_table.unmarkPairing(kLinkA));
    return res.slot;
}

}  // namespace

void setUp() {
    g_table.clear();
}

void tearDown() {}

static void test_unmarked_address_is_no_badge() {
    const Addr host = addr(0x10);
    int slot = 0;
    TEST_ASSERT_FALSE(g_table.isBadge(host.v, kPublic));
    TEST_ASSERT_EQUAL(static_cast<int>(Table::WriteResult::NOT_BADGE),
                      static_cast<int>(g_table.writeSec(Kind::OUR, kLinkA, sec(1))));
    Sec out;
    TEST_ASSERT_FALSE(g_table.readSec(Kind::OUR, host.v, kPublic, &out));
    TEST_ASSERT_FALSE(g_table.deleteSec(Kind::OUR, host.v, kPublic, &slot));
}

static void test_pending_entry_ends_with_its_link() {
    const Addr a = addr(0x21);
    pairOver(kLinkA, a, 7);
    TEST_ASSERT_TRUE(g_table.isBadge(a.v, kPublic));
    Sec out;
    TEST_ASSERT_TRUE(g_table.readSec(Kind::PEER, a.v, kPublic, &out));
    TEST_ASSERT_EQUAL_UINT8(7, out.ltk[0]);
    TEST_ASSERT_FALSE(g_table.knownName(a.v, kPublic, nullptr, 0));

    TEST_ASSERT_TRUE(g_table.unmarkPairing(kLinkA));
    TEST_ASSERT_FALSE(g_table.isBadge(a.v, kPublic));
    TEST_ASSERT_EQUAL(0, static_cast<int>(g_table.committedCount()));
}

static void test_commit_needs_both_records_and_keeps_first_name() {
    const Addr a = addr(0x22);
    g_table.markPairing(kLinkA, a.v, kPublic);
    g_table.writeSec(Kind::OUR, kLinkA, sec(1));
    TEST_ASSERT_EQUAL(-1, g_table.commit(a.v, kPublic, "Alice", kNowS).slot);
    g_table.writeSec(Kind::PEER, kLinkA, sec(1));
    const auto first = g_table.commit(a.v, kPublic, "Alice", kNowS);
    TEST_ASSERT_TRUE(first.slot >= 0);
    TEST_ASSERT_EQUAL(-1, first.evicted);
    TEST_ASSERT_TRUE(g_table.isCommitted(static_cast<size_t>(first.slot)));

    const auto again = g_table.commit(a.v, kPublic, "Mallory", kNowS + 60);
    TEST_ASSERT_EQUAL(first.slot, again.slot);
    char name[Table::kNameSize];
    TEST_ASSERT_TRUE(g_table.knownName(a.v, kPublic, name, sizeof(name)));
    TEST_ASSERT_EQUAL_STRING("Alice", name);
    TEST_ASSERT_EQUAL_INT64(kNowS + 60, g_table.slot(static_cast<size_t>(first.slot)).lastSeen);

    // A committed entry outlives its link.
    TEST_ASSERT_FALSE(g_table.unmarkPairing(kLinkA));
    TEST_ASSERT_TRUE(g_table.isBadge(a.v, kPublic));
}

/// Key byte a lookup of \p a finds, or -1.
static int keyOf(const Addr& a) {
    Sec out;
    return g_table.readSec(Kind::PEER, a.v, kPublic, &out) ? out.ltk[0] : -1;
}

static void test_pairing_again_keeps_stored_key_until_commit() {
    const Addr a = addr(0x24);
    const int s = knownBadge(a, "Alice");

    // The stored key is hidden while the badge pairs again, and is back after
    // a pairing that ends without a transfer, before or after its keys came.
    for (const bool withKeys : {false, true}) {
        g_table.markPairing(kLinkA, a.v, kPublic);
        TEST_ASSERT_EQUAL(0x24, keyOf(a));
        TEST_ASSERT_TRUE(g_table.startReplacing(kLinkA));
        TEST_ASSERT_FALSE(g_table.startReplacing(kLinkA));
        TEST_ASSERT_EQUAL(-1, keyOf(a));
        TEST_ASSERT_FALSE(g_table.knownName(a.v, kPublic, nullptr, 0));
        TEST_ASSERT_EQUAL(-1, g_table.commit(a.v, kPublic, "Mallory", kNowS).slot);
        if (withKeys) {
            g_table.writeSec(Kind::OUR, kLinkA, sec(9));
            g_table.writeSec(Kind::PEER, kLinkA, sec(9));
            TEST_ASSERT_EQUAL(9, keyOf(a));
        }
        TEST_ASSERT_EQUAL(withKeys, g_table.unmarkPairing(kLinkA));
        TEST_ASSERT_EQUAL(0x24, keyOf(a));
        TEST_ASSERT_EQUAL_STRING("Alice", g_table.slot(static_cast<size_t>(s)).name);
    }

    // The commit puts the new key and name into the same slot.
    pairOver(kLinkA, a, 9);
    const auto res = g_table.commit(a.v, kPublic, "Anna", kNowS);
    TEST_ASSERT_EQUAL(s, res.slot);
    TEST_ASSERT_EQUAL(-1, res.evicted);
    g_table.unmarkPairing(kLinkA);
    TEST_ASSERT_EQUAL(9, keyOf(a));
    TEST_ASSERT_EQUAL_STRING("Anna", g_table.slot(static_cast<size_t>(s)).name);
    TEST_ASSERT_EQUAL(1, static_cast<int>(g_table.committedCount()));
}

static void test_failed_key_is_noted_until_commit() {
    const Addr a = addr(0x25);
    TEST_ASSERT_FALSE(g_table.noteKeyFailed(a.v, kPublic));
    knownBadge(a, "Alice");
    TEST_ASSERT_FALSE(g_table.keyFailed(a.v, kPublic));
    TEST_ASSERT_TRUE(g_table.noteKeyFailed(a.v, kPublic));
    TEST_ASSERT_TRUE(g_table.keyFailed(a.v, kPublic));
    TEST_ASSERT_EQUAL(0x25, keyOf(a));
    g_table.commit(a.v, kPublic, "Alice", kNowS);
    TEST_ASSERT_FALSE(g_table.keyFailed(a.v, kPublic));
}

static void test_empty_name_is_filled_by_a_later_commit() {
    const Addr a = addr(0x23);
    knownBadge(a, "");
    g_table.commit(a.v, kPublic, "Bob", kNowS);
    char name[Table::kNameSize];
    TEST_ASSERT_TRUE(g_table.knownName(a.v, kPublic, name, sizeof(name)));
    TEST_ASSERT_EQUAL_STRING("Bob", name);
}

static void test_commit_beyond_capacity_evicts_oldest() {
    const int first = knownBadge(addr(0x31), "one");
    knownBadge(addr(0x32), "two");
    knownBadge(addr(0x33), "three");
    // Seeing the first one again makes the second the oldest.
    g_table.commit(addr(0x31).v, kPublic, "one", kNowS + 1);

    const Addr fourth = addr(0x34);
    pairOver(kLinkA, fourth, 4);
    const auto res = g_table.commit(fourth.v, kPublic, "four", kNowS + 2);
    TEST_ASSERT_TRUE(res.slot >= 0);
    TEST_ASSERT_TRUE(res.evicted >= 0);
    TEST_ASSERT_NOT_EQUAL(first, res.evicted);
    TEST_ASSERT_FALSE(g_table.isBadge(addr(0x32).v, kPublic));
    TEST_ASSERT_TRUE(g_table.isBadge(addr(0x31).v, kPublic));
    TEST_ASSERT_TRUE(g_table.isBadge(addr(0x33).v, kPublic));
    TEST_ASSERT_EQUAL(static_cast<int>(kCapacity), static_cast<int>(g_table.committedCount()));
}

static void test_pending_slots_exist_while_capacity_is_full() {
    knownBadge(addr(0x41), "a");
    knownBadge(addr(0x42), "b");
    knownBadge(addr(0x43), "c");
    pairOver(kLinkA, addr(0x44), 4);
    pairOver(kLinkB, addr(0x45), 5);
    TEST_ASSERT_EQUAL(static_cast<int>(kCapacity), static_cast<int>(g_table.committedCount()));
    TEST_ASSERT_TRUE(g_table.isBadge(addr(0x44).v, kPublic));
    TEST_ASSERT_TRUE(g_table.isBadge(addr(0x45).v, kPublic));
}

static void test_delete_both_records_removes_entry() {
    const Addr a = addr(0x51);
    const int s = knownBadge(a, "gone");
    int slot = -1;
    TEST_ASSERT_TRUE(g_table.deleteSec(Kind::OUR, a.v, kPublic, &slot));
    TEST_ASSERT_EQUAL(s, slot);
    TEST_ASSERT_TRUE(g_table.isCommitted(static_cast<size_t>(s)));
    TEST_ASSERT_FALSE(g_table.deleteSec(Kind::OUR, a.v, kPublic, &slot));
    TEST_ASSERT_TRUE(g_table.deleteSec(Kind::PEER, a.v, kPublic, &slot));
    TEST_ASSERT_EQUAL(s, slot);
    TEST_ASSERT_FALSE(g_table.isCommitted(static_cast<size_t>(s)));
    TEST_ASSERT_FALSE(g_table.isBadge(a.v, kPublic));
}

static void test_erase_names_committed_slot_only() {
    const Addr known = addr(0x61);
    const int s = knownBadge(known, "k");
    TEST_ASSERT_EQUAL(s, g_table.erase(known.v, kPublic));
    TEST_ASSERT_FALSE(g_table.isBadge(known.v, kPublic));

    const Addr pending = addr(0x62);
    pairOver(kLinkB, pending, 2);
    TEST_ASSERT_EQUAL(-1, g_table.erase(pending.v, kPublic));
    TEST_ASSERT_EQUAL(-1, g_table.erase(addr(0x63).v, kPublic));
}

static void test_load_round_trip_and_refusals() {
    const Addr a = addr(0x71);
    const int s = knownBadge(a, "Carol");
    const Table::Record rec = g_table.slot(static_cast<size_t>(s));

    g_table.clear();
    TEST_ASSERT_TRUE(g_table.load(static_cast<size_t>(s), rec));
    char name[Table::kNameSize];
    TEST_ASSERT_TRUE(g_table.knownName(a.v, kPublic, name, sizeof(name)));
    TEST_ASSERT_EQUAL_STRING("Carol", name);
    TEST_ASSERT_FALSE(g_table.load((static_cast<size_t>(s) + 1) % Table::kSlots, rec));  // duplicate

    // A commit after loading is newer than the loaded one.
    const auto later = knownBadge(addr(0x72), "Dave");
    TEST_ASSERT_TRUE(g_table.slot(static_cast<size_t>(later)).order > rec.order);

    g_table.clear();
    Table::Record pendingRec = rec;
    pendingRec.flags = static_cast<uint8_t>(Table::kUsed | Table::kHasOur | Table::kHasPeer);
    TEST_ASSERT_FALSE(g_table.load(0, pendingRec));
    Table::Record halfRec = rec;
    halfRec.flags = static_cast<uint8_t>(Table::kUsed | Table::kCommitted | Table::kHasOur);
    TEST_ASSERT_FALSE(g_table.load(0, halfRec));
    TEST_ASSERT_FALSE(g_table.load(Table::kSlots, rec));
    Table::Record longName = rec;
    std::memset(longName.name, 'x', sizeof(longName.name));
    TEST_ASSERT_TRUE(g_table.load(0, longName));
    TEST_ASSERT_TRUE(g_table.knownName(a.v, kPublic, name, sizeof(name)));
    TEST_ASSERT_EQUAL(static_cast<int>(Table::kNameSize - 1), static_cast<int>(std::strlen(name)));
}

static void test_by_recency_lists_newest_first() {
    knownBadge(addr(0x81), "old", kNowS);
    knownBadge(addr(0x82), "mid", kNowS + 1);
    knownBadge(addr(0x83), "new", kNowS + 2);
    pairOver(kLinkB, addr(0x84), 4);  // pending: not listed

    size_t slots[Table::kSlots];
    const size_t n = g_table.byRecency(slots, Table::kSlots);
    TEST_ASSERT_EQUAL(3, static_cast<int>(n));
    TEST_ASSERT_EQUAL_STRING("new", g_table.slot(slots[0]).name);
    TEST_ASSERT_EQUAL_STRING("mid", g_table.slot(slots[1]).name);
    TEST_ASSERT_EQUAL_STRING("old", g_table.slot(slots[2]).name);

    TEST_ASSERT_EQUAL(1, static_cast<int>(g_table.byRecency(slots, 1)));
    TEST_ASSERT_EQUAL_STRING("new", g_table.slot(slots[0]).name);
}

static void test_sighting_window_cuts_off_at_sixty_minutes() {
    constexpr uint32_t kWindowS = 60 * 60;
    constexpr uint32_t kSeenS = 5000;
    const Addr a = addr(0x91);
    const int s = knownBadge(a, "Erin");
    TEST_ASSERT_FALSE(g_table.sightedWithin(static_cast<size_t>(s), kSeenS, kWindowS));
    TEST_ASSERT_FALSE(g_table.sight(addr(0x92).v, kPublic, kSeenS));

    TEST_ASSERT_TRUE(g_table.sight(a.v, kPublic, kSeenS));
    TEST_ASSERT_TRUE(g_table.sightedWithin(static_cast<size_t>(s), kSeenS, kWindowS));
    TEST_ASSERT_TRUE(g_table.sightedWithin(static_cast<size_t>(s), kSeenS + kWindowS - 1, kWindowS));
    TEST_ASSERT_FALSE(g_table.sightedWithin(static_cast<size_t>(s), kSeenS + kWindowS, kWindowS));

    TEST_ASSERT_TRUE(g_table.sight(a.v, kPublic, kSeenS + kWindowS));
    TEST_ASSERT_TRUE(g_table.sightedWithin(static_cast<size_t>(s), kSeenS + kWindowS, kWindowS));

    g_table.erase(a.v, kPublic);
    const int again = knownBadge(a, "Erin");
    TEST_ASSERT_FALSE(g_table.sightedWithin(static_cast<size_t>(again), kSeenS + kWindowS, kWindowS));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_unmarked_address_is_no_badge);
    RUN_TEST(test_pending_entry_ends_with_its_link);
    RUN_TEST(test_commit_needs_both_records_and_keeps_first_name);
    RUN_TEST(test_pairing_again_keeps_stored_key_until_commit);
    RUN_TEST(test_failed_key_is_noted_until_commit);
    RUN_TEST(test_empty_name_is_filled_by_a_later_commit);
    RUN_TEST(test_commit_beyond_capacity_evicts_oldest);
    RUN_TEST(test_pending_slots_exist_while_capacity_is_full);
    RUN_TEST(test_delete_both_records_removes_entry);
    RUN_TEST(test_erase_names_committed_slot_only);
    RUN_TEST(test_load_round_trip_and_refusals);
    RUN_TEST(test_by_recency_lists_newest_first);
    RUN_TEST(test_sighting_window_cuts_off_at_sixty_minutes);
    return UNITY_END();
}
