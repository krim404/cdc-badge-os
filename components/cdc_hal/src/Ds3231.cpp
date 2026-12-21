/**
 * DS3231 real-time clock driver (Analog Devices data sheet 19-5170).
 */

#include "Ds3231.h"

namespace cdc::hal {

/** \brief Register addresses. */
static constexpr uint8_t REG_SECONDS = 0x00;
static constexpr uint8_t REG_MINUTES = 0x01;
static constexpr uint8_t REG_HOURS = 0x02;
static constexpr uint8_t REG_DAY = 0x03;
static constexpr uint8_t REG_DATE = 0x04;
static constexpr uint8_t REG_MONTH = 0x05;
static constexpr uint8_t REG_YEAR = 0x06;
static constexpr uint8_t REG_STATUS = 0x0F;
static constexpr uint8_t REG_TEMP_MSB = 0x11;
static constexpr uint8_t REG_TEMP_LSB = 0x12;

/** \brief Register bits. */
static constexpr uint8_t HOURS_12H = 0x40;        ///< 12-hour mode.
static constexpr uint8_t HOURS_PM = 0x20;         ///< PM in 12-hour mode.
static constexpr uint8_t HOURS_12H_VALUE = 0x1F;  ///< BCD hour 1 to 12 in 12-hour mode.
static constexpr uint8_t HOURS_24H_VALUE = 0x3F;  ///< BCD hour 0 to 23 in 24-hour mode.
static constexpr uint8_t MONTH_CENTURY = 0x80;    ///< Year register counts 2100 to 2199.
static constexpr uint8_t MONTH_VALUE = 0x1F;      ///< BCD month 1 to 12.
static constexpr uint8_t STATUS_OSF = 0x80;       ///< Oscillator stopped since the flag was cleared.
static constexpr int TEMP_FRACTION_SHIFT = 6;     ///< Quarter degrees in bits 7 and 6 of REG_TEMP_LSB.
static constexpr int QUARTERS_PER_DEGREE = 4;

/** \brief A register and the bits the data sheet fixes at 0 in it. */
struct ZeroBits {
    uint8_t reg;
    uint8_t mask;
};

static constexpr ZeroBits ZERO_BITS[] = {
    {REG_SECONDS, 0x80}, {REG_MINUTES, 0x80}, {REG_HOURS, 0x80}, {REG_DAY, 0xF8},
    {REG_DATE, 0xC0},    {REG_MONTH, 0x60},   {REG_STATUS, 0x70}, {REG_TEMP_LSB, 0x3F},
};

static constexpr int TM_EPOCH_YEAR = 1900;
static constexpr int CLOCK_YEAR_BASE = 2000;
static constexpr int YEARS_PER_CENTURY = 100;
static constexpr int HOURS_PER_HALF_DAY = 12;

/** \brief Value of a two-digit BCD byte, or -1 if a digit is above 9. */
static int fromBcd(uint8_t v) {
    const int hi = v >> 4;
    const int lo = v & 0x0F;
    return (hi > 9 || lo > 9) ? -1 : hi * 10 + lo;
}

/** \brief Two-digit BCD byte of \p v, 0 to 99. */
static uint8_t toBcd(int v) {
    return static_cast<uint8_t>(((v / 10) << 4) | (v % 10));
}

static bool inRange(int v, int lo, int hi) {
    return v >= lo && v <= hi;
}

/** \brief Days in \p month (1 to 12) of the Gregorian \p year. */
static int daysInMonth(int year, int month) {
    static constexpr int DAYS[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    return DAYS[month - 1] + ((month == 2 && leap) ? 1 : 0);
}

/** \brief Hour 0 to 23 of the hours register, or -1 if out of range. */
static int decodeHour(uint8_t reg) {
    if (!(reg & HOURS_12H)) return fromBcd(reg & HOURS_24H_VALUE);
    const int h12 = fromBcd(reg & HOURS_12H_VALUE);
    if (!inRange(h12, 1, HOURS_PER_HALF_DAY)) return -1;
    return h12 % HOURS_PER_HALF_DAY + ((reg & HOURS_PM) ? HOURS_PER_HALF_DAY : 0);
}

bool Ds3231::readRegisters(uint8_t (&regs)[REG_COUNT]) {
    const uint8_t first = REG_SECONDS;
    if (bus_.writeReadRaw(ADDRESS, &first, 1, regs, REG_COUNT) != ESP_OK) return false;
    for (const ZeroBits& z : ZERO_BITS) {
        if (regs[z.reg] & z.mask) return false;
    }
    return true;
}

Ds3231::ReadResult Ds3231::read(Reading& out) {
    uint8_t regs[REG_COUNT];
    if (!readRegisters(regs)) return ReadResult::NotFound;
    out.utc = {};
    out.temperatureQuarters = static_cast<int8_t>(regs[REG_TEMP_MSB]) * QUARTERS_PER_DEGREE +
                              (regs[REG_TEMP_LSB] >> TEMP_FRACTION_SHIFT);
    if (regs[REG_STATUS] & STATUS_OSF) return ReadResult::NotSet;

    const int sec = fromBcd(regs[REG_SECONDS]);
    const int min = fromBcd(regs[REG_MINUTES]);
    const int hour = decodeHour(regs[REG_HOURS]);
    const int mday = fromBcd(regs[REG_DATE]);
    const int month = fromBcd(regs[REG_MONTH] & MONTH_VALUE);
    const int yearInCentury = fromBcd(regs[REG_YEAR]);
    if (!inRange(sec, 0, 59) || !inRange(min, 0, 59) || !inRange(hour, 0, 23) ||
        !inRange(month, 1, 12) || !inRange(yearInCentury, 0, 99)) {
        return ReadResult::NotSet;
    }
    const int year = CLOCK_YEAR_BASE + yearInCentury +
                     ((regs[REG_MONTH] & MONTH_CENTURY) ? YEARS_PER_CENTURY : 0);
    if (!inRange(mday, 1, daysInMonth(year, month))) return ReadResult::NotSet;

    struct tm& utc = out.utc;
    utc.tm_sec = sec;
    utc.tm_min = min;
    utc.tm_hour = hour;
    utc.tm_mday = mday;
    utc.tm_mon = month - 1;
    utc.tm_year = year - TM_EPOCH_YEAR;
    return ReadResult::Ok;
}

bool Ds3231::write(const struct tm& utc) {
    const int year = utc.tm_year + TM_EPOCH_YEAR - CLOCK_YEAR_BASE;
    if (!inRange(year, 0, 2 * YEARS_PER_CENTURY - 1)) return false;

    uint8_t regs[REG_COUNT];
    if (!readRegisters(regs)) return false;

    // Registers 00h to 0Fh in one transaction: time and date, the alarm and
    // control registers as read, and the status with OSF cleared. The day
    // register counts 1 to 7; tm_wday counts 0 (Sunday) to 6.
    uint8_t frame[1 + REG_STATUS + 1] = {
        REG_SECONDS,
        toBcd(utc.tm_sec),
        toBcd(utc.tm_min),
        toBcd(utc.tm_hour),
        static_cast<uint8_t>(utc.tm_wday + 1),
        toBcd(utc.tm_mday),
        static_cast<uint8_t>(toBcd(utc.tm_mon + 1) |
                             (year >= YEARS_PER_CENTURY ? MONTH_CENTURY : 0)),
        toBcd(year % YEARS_PER_CENTURY),
    };
    for (uint8_t reg = REG_YEAR + 1; reg < REG_STATUS; ++reg) frame[1 + reg] = regs[reg];
    frame[1 + REG_STATUS] = static_cast<uint8_t>(regs[REG_STATUS] & ~STATUS_OSF);
    return bus_.writeRaw(ADDRESS, frame, sizeof(frame)) == ESP_OK;
}

} // namespace cdc::hal
