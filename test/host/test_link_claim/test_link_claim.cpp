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
    LinkClaim inUse = stranger(9000);
    inUse.inUse = true;

    const LinkClaim kept[] = {outgoing, encrypted, bonded, inUse, LinkClaim()};
    TEST_ASSERT_EQUAL(-1, oldestStrangerLink(kept, 0));

    const LinkClaim mixed[] = {outgoing, encrypted, bonded, inUse, stranger(0)};
    TEST_ASSERT_EQUAL(4, oldestStrangerLink(mixed, 0));
}

static void test_young_links_stay() {
    const LinkClaim links[] = {stranger(499), stranger(500)};
    TEST_ASSERT_EQUAL(1, oldestStrangerLink(links, 500));
    TEST_ASSERT_EQUAL(-1, oldestStrangerLink(links, 501));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_oldest_stranger_gives_way);
    RUN_TEST(test_protected_links_stay);
    RUN_TEST(test_young_links_stay);
    return UNITY_END();
}
