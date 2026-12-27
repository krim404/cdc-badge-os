// Host unit tests for the choice of the connection that gives way to an own
// connect (cdc_hal/LinkClaim.h):
//   - the oldest incoming link that is neither encrypted nor bonded nor in use
//   - no other link is ever chosen, whatever its age
//   - links younger than the minimum age keep their slot
// Run with: pio test -e native

#include <unity.h>

#include "cdc_hal/LinkClaim.h"

using cdc::hal::LinkClaim;
using cdc::hal::oldestStrangerLink;

namespace {

LinkClaim stranger(uint32_t ageMs) {
    LinkClaim l;
    l.incoming = true;
    l.ageMs = ageMs;
    return l;
}

}  // namespace

void setUp() {}
void tearDown() {}

static void test_oldest_stranger_gives_way() {
    const LinkClaim links[] = {stranger(100), stranger(300), stranger(200)};
    TEST_ASSERT_EQUAL(1, oldestStrangerLink(links, 0));
}

static void test_protected_links_stay() {
    LinkClaim outgoing = stranger(9000);
    outgoing.incoming = false;
    LinkClaim encrypted = stranger(9000);
    encrypted.encrypted = true;
    LinkClaim bonded = stranger(9000);
    bonded.bonded = true;
    LinkClaim waiting = stranger(9000);
    waiting.waiting = true;
    LinkClaim inUse = stranger(9000);
    inUse.inUse = true;

    const LinkClaim kept[] = {outgoing, encrypted, bonded, inUse, waiting, LinkClaim()};
    TEST_ASSERT_EQUAL(-1, oldestStrangerLink(kept, 0));

    const LinkClaim mixed[] = {outgoing, encrypted, bonded, inUse, stranger(0)};
    TEST_ASSERT_EQUAL(4, oldestStrangerLink(mixed, 0));
}

static void test_young_links_stay() {
    const LinkClaim links[] = {stranger(499), stranger(500)};
    TEST_ASSERT_EQUAL(1, oldestStrangerLink(links, 500));
    TEST_ASSERT_EQUAL(-1, oldestStrangerLink(links, 501));
}

static void test_copied_address_and_waiting_offer_protect_only_for_a_time() {
    LinkClaim bonded = stranger(cdc::hal::BONDED_LINK_SECURE_MS - 1);
    bonded.bonded = true;
    TEST_ASSERT_FALSE(cdc::hal::isStrangerLink(bonded));
    ++bonded.ageMs;
    TEST_ASSERT_TRUE(cdc::hal::isStrangerLink(bonded));
    bonded.encrypted = true;
    TEST_ASSERT_FALSE(cdc::hal::isStrangerLink(bonded));

    LinkClaim waiting = stranger(cdc::hal::WAITING_LINK_KEEP_MS - 1);
    waiting.waiting = true;
    TEST_ASSERT_FALSE(cdc::hal::isStrangerLink(waiting));
    ++waiting.ageMs;
    TEST_ASSERT_TRUE(cdc::hal::isStrangerLink(waiting));
    waiting.inUse = true;
    TEST_ASSERT_FALSE(cdc::hal::isStrangerLink(waiting));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_oldest_stranger_gives_way);
    RUN_TEST(test_protected_links_stay);
    RUN_TEST(test_young_links_stay);
    RUN_TEST(test_copied_address_and_waiting_offer_protect_only_for_a_time);
    return UNITY_END();
}
