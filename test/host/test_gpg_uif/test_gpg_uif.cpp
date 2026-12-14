/**
 * \file
 * \brief Host test for the OpenPGP user interaction flag rules (uif.cpp):
 *        the DO codec of D6 to D8 and which changes PUT DATA and the badge
 *        menu accept.
 *
 * Run with: pio test -e native -f host/test_gpg_uif
 */

#include "../../../components/mod_gpg/src/openpgp/uif.cpp"

#include <cstdint>
#include <unity.h>

void setUp(void) {}
void tearDown(void) {}

static constexpr uint8_t kModes[] = {UIF_OFF, UIF_ON, UIF_FIXED, UIF_CACHED, UIF_CACHED_FIXED};

/// The DO is the mode and the button feature byte 20.
static void test_do_codec(void) {
    for (uint8_t mode : kModes) {
        uint8_t data[UIF_DO_LEN];
        uif_build_do(mode, data);
        TEST_ASSERT_EQUAL_HEX8(mode, data[0]);
        TEST_ASSERT_EQUAL_HEX8(0x20, data[1]);
        uint8_t parsed = 0xFF;
        TEST_ASSERT_EQUAL_HEX16(0x9000, uif_parse_do(data, sizeof(data), &parsed));
        TEST_ASSERT_EQUAL_HEX8(mode, parsed);
    }
}

/// Wrong length 6700; unknown mode or feature byte 6A80; the mode stays untouched.
static void test_do_rejects(void) {
    const uint8_t one[] = {UIF_ON};
    const uint8_t three[] = {UIF_ON, 0x20, 0x00};
    const uint8_t mode5[] = {0x05, 0x20};
    const uint8_t no_button[] = {UIF_ON, 0x00};
    uint8_t mode = 0xEE;
    TEST_ASSERT_EQUAL_HEX16(0x6700, uif_parse_do(one, sizeof(one), &mode));
    TEST_ASSERT_EQUAL_HEX16(0x6700, uif_parse_do(three, sizeof(three), &mode));
    TEST_ASSERT_EQUAL_HEX16(0x6700, uif_parse_do(nullptr, 0, &mode));
    TEST_ASSERT_EQUAL_HEX16(0x6A80, uif_parse_do(mode5, sizeof(mode5), &mode));
    TEST_ASSERT_EQUAL_HEX16(0x6A80, uif_parse_do(no_button, sizeof(no_button), &mode));
    TEST_ASSERT_EQUAL_HEX8(0xEE, mode);
}

/// Which modes ask for a touch, cache it, or are permanent.
static void test_mode_properties(void) {
    TEST_ASSERT_FALSE(uif_requires_touch(UIF_OFF));
    TEST_ASSERT_TRUE(uif_requires_touch(UIF_ON));
    TEST_ASSERT_TRUE(uif_requires_touch(UIF_FIXED));
    TEST_ASSERT_TRUE(uif_requires_touch(UIF_CACHED));
    TEST_ASSERT_TRUE(uif_requires_touch(UIF_CACHED_FIXED));
    TEST_ASSERT_FALSE(uif_requires_touch(0x05));
    TEST_ASSERT_TRUE(uif_cached(UIF_CACHED));
    TEST_ASSERT_TRUE(uif_cached(UIF_CACHED_FIXED));
    TEST_ASSERT_FALSE(uif_cached(UIF_ON));
    TEST_ASSERT_TRUE(uif_fixed(UIF_FIXED));
    TEST_ASSERT_TRUE(uif_fixed(UIF_CACHED_FIXED));
    TEST_ASSERT_FALSE(uif_fixed(UIF_CACHED));
}

/// A permanent mode never changes, not even to itself (OpenPGP 3.4.1: PUT
/// DATA aborts while the old content is 02).
static void test_fixed_stays(void) {
    for (uint8_t next : kModes) {
        TEST_ASSERT_EQUAL(UIF_CHANGE_FIXED, uif_change(UIF_FIXED, next));
        TEST_ASSERT_EQUAL(UIF_CHANGE_FIXED, uif_change(UIF_CACHED_FIXED, next));
    }
}

/// Asking less often (on > cached > off) lowers; same or stricter is fine;
/// a permanent target is fine as far as the rank goes.
static void test_lowering(void) {
    TEST_ASSERT_EQUAL(UIF_CHANGE_LOWERS, uif_change(UIF_ON, UIF_OFF));
    TEST_ASSERT_EQUAL(UIF_CHANGE_LOWERS, uif_change(UIF_ON, UIF_CACHED));
    TEST_ASSERT_EQUAL(UIF_CHANGE_LOWERS, uif_change(UIF_ON, UIF_CACHED_FIXED));
    TEST_ASSERT_EQUAL(UIF_CHANGE_LOWERS, uif_change(UIF_CACHED, UIF_OFF));
    TEST_ASSERT_EQUAL(UIF_CHANGE_OK, uif_change(UIF_OFF, UIF_CACHED));
    TEST_ASSERT_EQUAL(UIF_CHANGE_OK, uif_change(UIF_OFF, UIF_ON));
    TEST_ASSERT_EQUAL(UIF_CHANGE_OK, uif_change(UIF_CACHED, UIF_ON));
    TEST_ASSERT_EQUAL(UIF_CHANGE_OK, uif_change(UIF_CACHED, UIF_CACHED_FIXED));
    TEST_ASSERT_EQUAL(UIF_CHANGE_OK, uif_change(UIF_ON, UIF_FIXED));
    TEST_ASSERT_EQUAL(UIF_CHANGE_OK, uif_change(UIF_OFF, UIF_OFF));
    TEST_ASSERT_EQUAL(UIF_CHANGE_OK, uif_change(UIF_ON, UIF_ON));
}

static void test_invalid_target(void) {
    TEST_ASSERT_EQUAL(UIF_CHANGE_INVALID, uif_change(UIF_OFF, 0x05));
    TEST_ASSERT_EQUAL(UIF_CHANGE_INVALID, uif_change(UIF_ON, 0xFF));
}

int main(int, char **) {
    UNITY_BEGIN();
    RUN_TEST(test_do_codec);
    RUN_TEST(test_do_rejects);
    RUN_TEST(test_mode_properties);
    RUN_TEST(test_fixed_stays);
    RUN_TEST(test_lowering);
    RUN_TEST(test_invalid_target);
    return UNITY_END();
}
