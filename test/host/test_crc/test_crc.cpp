/**
 * \file
 * \brief Known-answer tests of the firmware CRCs: the ISO 13239 CRC16 of the
 *        Yubico OTP HID challenge-response frames (OtpHidCr::crc16) and the
 *        RFC 4880 CRC-24 of the OpenPGP armor checksum (crc24.h).
 *
 * Check values: CRC-16/X-25 of "123456789" is 0x906E, the one's complement of
 * the raw register OtpHidCr::crc16 returns; a frame followed by its
 * complemented CRC (little-endian) leaves the residual 0xF0B8 that yubico-c
 * ykcrc.c checks. CRC-24/OPENPGP of "123456789" is 0x21CF02; the armored
 * message of RFC 4880 section 6.6 carries the checksum "=njUN" (0x9E350D).
 */

#include "../../../components/mod_otphid/include/mod_otphid/OtpHidCr.h"
#include "../../../components/mod_gpg/src/openpgp/crc24.h"

#include <cstdint>
#include <cstring>
#include <unity.h>

using cdc::mod_gpg::crc24;
using cdc::mod_otphid::OtpHidCr;

void setUp(void) {}
void tearDown(void) {}

static const uint8_t kCheckInput[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};

static void test_crc16_empty_is_init(void) {
    TEST_ASSERT_EQUAL_HEX16(0xFFFF, OtpHidCr::crc16(nullptr, 0));
}

static void test_crc16_check_value(void) {
    const uint16_t crc = OtpHidCr::crc16(kCheckInput, sizeof(kCheckInput));
    TEST_ASSERT_EQUAL_HEX16(0x6F91, crc);
    TEST_ASSERT_EQUAL_HEX16(0x906E, static_cast<uint16_t>(~crc));
}

/// A 20-byte response (HMAC-SHA1 of RFC 2202 test case 1) with its
/// complemented CRC appended little-endian, as the badge sends it.
static void test_crc16_response_residual(void) {
    uint8_t frame[22] = {0xB6, 0x17, 0x31, 0x86, 0x55, 0x05, 0x72, 0x64, 0xE2, 0x8B,
                         0xC0, 0xB6, 0xFB, 0x37, 0x8C, 0x8E, 0xF1, 0x46, 0xBE, 0x00};
    const uint16_t crc = static_cast<uint16_t>(~OtpHidCr::crc16(frame, 20));
    TEST_ASSERT_EQUAL_HEX16(0x5457, crc);
    frame[20] = static_cast<uint8_t>(crc & 0xFF);
    frame[21] = static_cast<uint8_t>(crc >> 8);
    TEST_ASSERT_EQUAL_HEX16(0xF0B8, OtpHidCr::crc16(frame, sizeof(frame)));
}

static void test_crc24_empty_is_init(void) {
    TEST_ASSERT_EQUAL_HEX32(0xB704CE, crc24(nullptr, 0));
}

static void test_crc24_check_value(void) {
    TEST_ASSERT_EQUAL_HEX32(0x21CF02, crc24(kCheckInput, sizeof(kCheckInput)));
}

/// Binary body of the RFC 4880 section 6.6 armored message.
static void test_crc24_rfc4880_example(void) {
    static const uint8_t kBody[] = {
        0xC8, 0x38, 0x01, 0x3B, 0x6D, 0x96, 0xC4, 0x11, 0xEF, 0xEC, 0xEF, 0x17,
        0xEC, 0xEF, 0xE3, 0xCA, 0x00, 0x04, 0xCE, 0x89, 0x79, 0xEA, 0x25, 0x0A,
        0x89, 0x79, 0x95, 0xF9, 0x79, 0xA9, 0x0A, 0xD9, 0xA9, 0xA9, 0x05, 0x0A,
        0x89, 0x0A, 0xC5, 0xA9, 0xC9, 0x45, 0xA9, 0x40, 0xC1, 0xA2, 0xFC, 0xD2,
        0xBC, 0x14, 0x85, 0x8C, 0xD4, 0xA2, 0x54, 0x7B, 0x2E, 0x00,
    };
    TEST_ASSERT_EQUAL_HEX32(0x9E350D, crc24(kBody, sizeof(kBody)));
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_crc16_empty_is_init);
    RUN_TEST(test_crc16_check_value);
    RUN_TEST(test_crc16_response_residual);
    RUN_TEST(test_crc24_empty_is_init);
    RUN_TEST(test_crc24_check_value);
    RUN_TEST(test_crc24_rfc4880_example);
    return UNITY_END();
}
