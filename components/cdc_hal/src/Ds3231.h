#pragma once

#include "cdc_hal/II2cBus.h"
#include <cstdint>
#include <ctime>

namespace cdc::hal {

/**
 * \brief DS3231 battery-backed real-time clock on an I2C bus (Analog Devices
 *        DS3231 data sheet, 19-5170).
 *
 * The clock holds UTC in 24-hour format. A device at \ref ADDRESS counts as a
 * DS3231 only if every bit the data sheet fixes at 0 in registers 00h to 06h,
 * 0Fh and 12h reads 0, so another chip at 68h is never written.
 * Only raw bus transfers are used; no device slot of the bus is taken.
 */
class Ds3231 {
public:
    /** \brief Fixed 7-bit I2C address. */
    static constexpr uint8_t ADDRESS = 0x68;

    /** \brief Outcome of \ref read. */
    enum class ReadResult {
        NotFound,  ///< No DS3231 answers at \ref ADDRESS.
        NotSet,    ///< Oscillator stop flag set or a field out of range: the time is not valid.
        Ok,        ///< The reading holds a valid time.
    };

    /** \brief Registers of the clock as \ref read decodes them. */
    struct Reading {
        /** \brief UTC time on Ok: tm_year, tm_mon, tm_mday, tm_hour, tm_min and tm_sec; the other fields are 0. */
        struct tm utc;
        /** \brief Temperature in 0.25 degC steps, unless NotFound. */
        int temperatureQuarters;
    };

    explicit Ds3231(II2cBus& bus) : bus_(bus) {}

    /** \brief Reads time and temperature of the clock. */
    ReadResult read(Reading& out);

    /**
     * \brief Sets the clock and clears its oscillator stop flag.
     * \param utc UTC time, year 2000 to 2199.
     * \return `true` if a DS3231 took the time.
     */
    bool write(const struct tm& utc);

private:
    /** \brief Registers 00h to 12h. */
    static constexpr size_t REG_COUNT = 0x13;

    /** \brief Reads registers 00h to 12h; `true` if they come from a DS3231. */
    bool readRegisters(uint8_t (&regs)[REG_COUNT]);

    II2cBus& bus_;
};

} // namespace cdc::hal
