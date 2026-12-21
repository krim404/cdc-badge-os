/**
 * \file
 * \brief Host unit test for the DS3231 real-time clock driver.
 *
 * Compiles components/cdc_hal/src/Ds3231.cpp on the host against a register
 * model of the DS3231 (Analog Devices data sheet 19-5170) on a fake I2C bus.
 * Covers detection, the identity check that keeps other chips at 68h
 * untouched, the oscillator stop flag, BCD and 12-hour decoding, the month
 * length, the century bit, the temperature, and a write in one transaction
 * that keeps the alarm and control registers, with a read round trip.
 */

#include "../../../components/cdc_hal/src/Ds3231.cpp"

#include "../fakes/Ds3231Model.h"

#include <unity.h>

using cdc::hal::Ds3231;

static constexpr uint8_t kRegHours = 0x02;
static constexpr uint8_t kRegMonth = 0x05;
static constexpr uint8_t kRegStatus = Ds3231Model::kRegStatus;
static constexpr uint8_t kRegTempMsb = 0x11;
static constexpr uint8_t kRegTempLsb = 0x12;
static constexpr uint8_t kOsf = Ds3231Model::kOsf;

static Ds3231Model s_bus;

void setUp(void) {
    s_bus = Ds3231Model();
    s_bus.powerOn();
}
void tearDown(void) {}

static struct tm utcTime(int year, int month, int day, int hour, int min, int sec, int wday) {
    struct tm t = {};
    t.tm_year = year - 1900;
    t.tm_mon = month - 1;
    t.tm_mday = day;
    t.tm_hour = hour;
    t.tm_min = min;
    t.tm_sec = sec;
    t.tm_wday = wday;
    return t;
}

static void test_absent_is_not_found(void) {
    s_bus.present = false;
    Ds3231 clock(s_bus);
    Ds3231::Reading r;
    TEST_ASSERT_TRUE(clock.read(r) == Ds3231::ReadResult::NotFound);
    TEST_ASSERT_FALSE(clock.write(utcTime(2026, 12, 21, 13, 45, 7, 1)));
}

static void test_other_chip_is_never_written(void) {
    s_bus.regs[kRegTempLsb] = 0x01;  // bits 5..0 are always 0 on a DS3231
    Ds3231 clock(s_bus);
    Ds3231::Reading r;
    TEST_ASSERT_TRUE(clock.read(r) == Ds3231::ReadResult::NotFound);
    TEST_ASSERT_FALSE(clock.write(utcTime(2026, 12, 21, 13, 45, 7, 1)));
    TEST_ASSERT_EQUAL_UINT(0, s_bus.writes);
}

static void test_power_on_is_not_set(void) {
    Ds3231 clock(s_bus);
    Ds3231::Reading r;
    TEST_ASSERT_TRUE(clock.read(r) == Ds3231::ReadResult::NotSet);
    TEST_ASSERT_EQUAL_INT(25 * 4, r.temperatureQuarters);
}

static void test_write_then_read_round_trip(void) {
    Ds3231 clock(s_bus);
    TEST_ASSERT_TRUE(clock.write(utcTime(2026, 12, 21, 13, 45, 7, 1)));
    TEST_ASSERT_EQUAL_HEX8(0x07, s_bus.regs[0x00]);
    TEST_ASSERT_EQUAL_HEX8(0x45, s_bus.regs[0x01]);
    TEST_ASSERT_EQUAL_HEX8(0x13, s_bus.regs[kRegHours]);
    TEST_ASSERT_EQUAL_HEX8(0x02, s_bus.regs[0x03]);
    TEST_ASSERT_EQUAL_HEX8(0x21, s_bus.regs[0x04]);
    TEST_ASSERT_EQUAL_HEX8(0x12, s_bus.regs[kRegMonth]);
    TEST_ASSERT_EQUAL_HEX8(0x26, s_bus.regs[0x06]);
    TEST_ASSERT_EQUAL_HEX8(0x00, s_bus.regs[kRegStatus] & kOsf);

    Ds3231::Reading r;
    TEST_ASSERT_TRUE(clock.read(r) == Ds3231::ReadResult::Ok);
    TEST_ASSERT_EQUAL_INT(2026 - 1900, r.utc.tm_year);
    TEST_ASSERT_EQUAL_INT(11, r.utc.tm_mon);
    TEST_ASSERT_EQUAL_INT(21, r.utc.tm_mday);
    TEST_ASSERT_EQUAL_INT(13, r.utc.tm_hour);
    TEST_ASSERT_EQUAL_INT(45, r.utc.tm_min);
    TEST_ASSERT_EQUAL_INT(7, r.utc.tm_sec);
}

static void test_write_is_one_transaction_keeping_other_registers(void) {
    s_bus.regs[0x07] = 0x30;  // alarm 1 seconds
    s_bus.regs[0x0E] = 0x1C;  // control, power-on value
    s_bus.regs[kRegStatus] = kOsf | 0x08;  // EN32kHz set
    Ds3231 clock(s_bus);
    TEST_ASSERT_TRUE(clock.write(utcTime(2026, 12, 21, 13, 45, 7, 1)));
    TEST_ASSERT_EQUAL_UINT(1, s_bus.writes);
    TEST_ASSERT_EQUAL_HEX8(0x30, s_bus.regs[0x07]);
    TEST_ASSERT_EQUAL_HEX8(0x1C, s_bus.regs[0x0E]);
    TEST_ASSERT_EQUAL_HEX8(0x08, s_bus.regs[kRegStatus]);
}

static void test_month_length(void) {
    Ds3231 clock(s_bus);
    Ds3231::Reading r;
    TEST_ASSERT_TRUE(clock.write(utcTime(2028, 2, 29, 0, 0, 0, 2)));
    TEST_ASSERT_TRUE(clock.read(r) == Ds3231::ReadResult::Ok);
    s_bus.regs[0x06] = 0x27;  // 2027-02-29 does not exist
    TEST_ASSERT_TRUE(clock.read(r) == Ds3231::ReadResult::NotSet);
    s_bus.regs[0x04] = 0x31;  // 2027-02-31
    TEST_ASSERT_TRUE(clock.read(r) == Ds3231::ReadResult::NotSet);
}

static void test_century_bit(void) {
    Ds3231 clock(s_bus);
    TEST_ASSERT_TRUE(clock.write(utcTime(2100, 3, 1, 0, 0, 0, 1)));
    TEST_ASSERT_EQUAL_HEX8(0x83, s_bus.regs[kRegMonth]);
    TEST_ASSERT_EQUAL_HEX8(0x00, s_bus.regs[0x06]);
    Ds3231::Reading r;
    TEST_ASSERT_TRUE(clock.read(r) == Ds3231::ReadResult::Ok);
    TEST_ASSERT_EQUAL_INT(2100 - 1900, r.utc.tm_year);
    TEST_ASSERT_FALSE(clock.write(utcTime(2200, 1, 1, 0, 0, 0, 3)));
}

static void test_twelve_hour_mode(void) {
    Ds3231 clock(s_bus);
    TEST_ASSERT_TRUE(clock.write(utcTime(2026, 6, 1, 0, 0, 0, 1)));
    Ds3231::Reading r;
    const struct {
        uint8_t reg;
        int hour;
    } cases[] = {{0x52, 0}, {0x41, 1}, {0x72, 12}, {0x61, 13}, {0x71, 23}};
    for (const auto& c : cases) {
        s_bus.regs[kRegHours] = c.reg;
        TEST_ASSERT_TRUE(clock.read(r) == Ds3231::ReadResult::Ok);
        TEST_ASSERT_EQUAL_INT(c.hour, r.utc.tm_hour);
    }
    s_bus.regs[kRegHours] = 0x53;  // 13 in 12-hour mode
    TEST_ASSERT_TRUE(clock.read(r) == Ds3231::ReadResult::NotSet);
}

static void test_invalid_bcd_is_not_set(void) {
    Ds3231 clock(s_bus);
    TEST_ASSERT_TRUE(clock.write(utcTime(2026, 6, 1, 0, 0, 0, 1)));
    s_bus.regs[0x00] = 0x5A;
    Ds3231::Reading r;
    TEST_ASSERT_TRUE(clock.read(r) == Ds3231::ReadResult::NotSet);
}

static void test_negative_temperature(void) {
    s_bus.regs[kRegTempMsb] = 0xFF;  // -0.25 degC
    s_bus.regs[kRegTempLsb] = 0xC0;
    Ds3231 clock(s_bus);
    Ds3231::Reading r;
    clock.read(r);
    TEST_ASSERT_EQUAL_INT(-1, r.temperatureQuarters);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_absent_is_not_found);
    RUN_TEST(test_other_chip_is_never_written);
    RUN_TEST(test_power_on_is_not_set);
    RUN_TEST(test_write_then_read_round_trip);
    RUN_TEST(test_write_is_one_transaction_keeping_other_registers);
    RUN_TEST(test_month_length);
    RUN_TEST(test_century_bit);
    RUN_TEST(test_twelve_hour_mode);
    RUN_TEST(test_invalid_bcd_is_not_set);
    RUN_TEST(test_negative_temperature);
    return UNITY_END();
}
