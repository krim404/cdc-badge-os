/**
 * \file
 * \brief Host unit test for the TLS certificate validity period rule.
 *
 * mbedTLS rejects a server chain when any certificate keeps a nonzero flag.
 * With a set clock an expired or not yet valid certificate keeps its date flag
 * and is rejected. With an unset clock the date flags are cleared, so only a
 * certificate that expired before the firmware was built is rejected for its
 * date, and every other flag stays.
 */

#include "cdc_hal/TlsTrust.h"

#include <unity.h>

using cdc::hal::tlsCertFlagsForClock;

static constexpr bool kClockSet = true;
static constexpr bool kClockUnset = false;

void setUp() {}
void tearDown() {}

void test_clock_unset_ignores_validity_period() {
    TEST_ASSERT_EQUAL_HEX32(0, tlsCertFlagsForClock(MBEDTLS_X509_BADCERT_EXPIRED, kClockUnset, false));
    TEST_ASSERT_EQUAL_HEX32(0, tlsCertFlagsForClock(MBEDTLS_X509_BADCERT_FUTURE, kClockUnset, false));
}

void test_clock_unset_keeps_bundle_lookup_flag() {
    const uint32_t chainTop = MBEDTLS_X509_BADCERT_NOT_TRUSTED | MBEDTLS_X509_BADCERT_FUTURE;
    TEST_ASSERT_EQUAL_HEX32(MBEDTLS_X509_BADCERT_NOT_TRUSTED, tlsCertFlagsForClock(chainTop, kClockUnset, false));
}

void test_other_flags_kept_in_both_states() {
    const uint32_t other = MBEDTLS_X509_BADCERT_CN_MISMATCH | MBEDTLS_X509_BADCERT_BAD_MD;
    const uint32_t withDates = other | MBEDTLS_X509_BADCERT_EXPIRED | MBEDTLS_X509_BADCERT_FUTURE;
    TEST_ASSERT_EQUAL_HEX32(withDates, tlsCertFlagsForClock(withDates, kClockSet, false));
    TEST_ASSERT_EQUAL_HEX32(0, tlsCertFlagsForClock(0, kClockSet, false));
    TEST_ASSERT_EQUAL_HEX32(other, tlsCertFlagsForClock(withDates, kClockUnset, false));
}

void test_clock_unset_rejects_certificate_expired_at_build() {
    TEST_ASSERT_EQUAL_HEX32(MBEDTLS_X509_BADCERT_EXPIRED,
                            tlsCertFlagsForClock(MBEDTLS_X509_BADCERT_FUTURE, kClockUnset, true));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_clock_unset_rejects_certificate_expired_at_build);
    RUN_TEST(test_clock_unset_ignores_validity_period);
    RUN_TEST(test_clock_unset_keeps_bundle_lookup_flag);
    RUN_TEST(test_other_flags_kept_in_both_states);
    return UNITY_END();
}
