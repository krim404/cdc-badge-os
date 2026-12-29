#pragma once

#include "cdc_core/IService.h"
#include <cstdint>
#include <ctime>

namespace cdc::hal {

/** \brief Accepted timezone offsets, hours from UTC. */
constexpr int TZ_OFFSET_MIN_HOURS = -12;
constexpr int TZ_OFFSET_MAX_HOURS = 14;

/** \brief Whether \p hours is an accepted timezone offset. */
constexpr bool isValidTimezoneOffset(int hours) {
    return hours >= TZ_OFFSET_MIN_HOURS && hours <= TZ_OFFSET_MAX_HOURS;
}

/** \brief Hours that daylight saving time adds to the timezone offset. */
constexpr int DST_SHIFT_HOURS = 1;

/**
 * \brief UTC offset in effect, in hours.
 * \param timezoneHours Timezone offset (standard time) in hours from UTC.
 * \param daylightSaving Whether daylight saving time is on.
 */
constexpr int utcOffsetHours(int timezoneHours, bool daylightSaving) {
    return timezoneHours + (daylightSaving ? DST_SHIFT_HOURS : 0);
}

/** \brief Largest difference a set clock takes over from the DS3231, seconds. */
constexpr time_t MAX_DRIFT_CORRECTION_S = 15 * 60;

/** \brief Difference from which on a set clock is corrected at any check, seconds. */
constexpr time_t EARLY_CORRECTION_S = 5;

/** \brief Whether \p drift seconds are too many to wait for the next \ref ClockSync::Correct. */
constexpr bool driftUrgent(time_t drift) {
    return drift >= EARLY_CORRECTION_S || drift <= -EARLY_CORRECTION_S;
}

/** \brief Whether a drift correction may apply \p drift seconds. */
constexpr bool driftCorrectable(time_t drift) {
    return drift >= -MAX_DRIFT_CORRECTION_S && drift <= MAX_DRIFT_CORRECTION_S;
}

/** \brief What \ref IRtc::syncExternalClock may do after reading the DS3231. */
enum class ClockSync : uint8_t {
    Check,    ///< Set whichever clock is unset or missed the last set of the badge clock, and correct
              ///< an urgent drift (\ref driftUrgent).
    Correct,  ///< Like Check, and correct any drift of the badge clock.
    Load,     ///< User request: set the badge clock from the DS3231, however far off it is.
    Store,    ///< User request: set the DS3231 from the badge clock.
};

/** \brief Clock that \ref clockSyncAction sets. */
enum class ClockAction : uint8_t { None, LoadSystem, StoreExternal };

/**
 * \brief Which clock to set from the other one.
 * \param mode What the caller asks for.
 * \param systemSet Whether the badge clock is set.
 * \param externalValid Whether the DS3231 holds a plausible time.
 * \param externalStale Whether the DS3231 has to take the badge time: it missed
 *        the last set of the badge clock, or was attached without a valid time.
 * \param drift DS3231 time minus badge time, seconds.
 */
constexpr ClockAction clockSyncAction(ClockSync mode, bool systemSet, bool externalValid,
                                      bool externalStale, time_t drift) {
    const ClockAction load = externalValid ? ClockAction::LoadSystem : ClockAction::None;
    if (mode == ClockSync::Load) return load;
    if (mode == ClockSync::Store) return systemSet ? ClockAction::StoreExternal : ClockAction::None;
    if (!systemSet) return load;
    if (externalStale) return ClockAction::StoreExternal;
    const bool due = mode == ClockSync::Correct || driftUrgent(drift);
    return due && driftCorrectable(drift) ? load : ClockAction::None;
}

/** \brief Outcome of \ref IRtc::syncExternalClock. */
struct ExternalClockReading {
    bool found = false;           ///< A DS3231 answered on the expansion bus.
    bool valid = false;           ///< It holds a valid time not before the firmware build date.
    bool loaded = false;          ///< The system time was set from it.
    bool stored = false;          ///< It was set from the system time and reads back that time.
    time_t time = 0;              ///< Its time, when valid.
    time_t drift = 0;             ///< Its time minus the system time after the sync, when valid, seconds.
    int temperatureQuarters = 0;  ///< Its temperature in 0.25 degC steps, when found.
    time_t lastSync = 0;          ///< Time one of the two clocks was last set from the other, 0 if never since boot.
};

/**
 * RTC (Real-Time Clock) Interface
 *
 * Uses the system time of the ESP32-S3. Time survives light sleep, deep sleep
 * and software resets, but not a power loss; a DS3231 on the expansion bus
 * carries it across one (see Rtc.cpp). The clock counts as set when it
 * is not before the firmware build date; the setters reject earlier times.
 */
class IRtc : public core::IService {
public:
    virtual ~IRtc() = default;

    /**
     * Get current time as struct tm
     */
    virtual void getTime(struct tm* timeinfo) const = 0;

    /**
     * Get time as formatted string "HH:MM"
     */
    virtual void getTimeStr(char* buf, size_t bufLen) const = 0;

    /**
     * Get date as formatted string "YYYY-MM-DD"
     */
    virtual void getDateStr(char* buf, size_t bufLen) const = 0;

    /**
     * Set the local time of day (hour 0-23, minute 0-59, second 0-59),
     * keeping the date. While the clock is not set, only the time of day
     * changes and the clock stays unset until setDate or setTimestamp supply
     * a date. Returns true if the time was written.
     */
    virtual bool setTime(int hour, int minute, int second) = 0;

    /**
     * Set the local date (year, month 1-12, day that exists in that month),
     * keeping the time of day. Returns true if the clock was set.
     */
    virtual bool setDate(int year, int month, int day) = 0;

    /**
     * Set the clock from a Unix timestamp and mark it as set. Rejects a time
     * before the firmware build date. Returns true if the clock was set.
     */
    virtual bool setTimestamp(time_t timestamp) = 0;

    /**
     * Get Unix timestamp
     */
    virtual time_t getTimestamp() const = 0;

    /**
     * Check if the clock is set: it was not before the firmware build date at
     * boot, or a setter succeeded since.
     */
    virtual bool isTimeSet() const = 0;

    /**
     * Unix time the clock was last set by setTimestamp (also the path of
     * setDate, of setTime on a set clock and of SNTP), kept across power
     * loss; 0 if it was never set.
     */
    virtual time_t getLastSetTime() const = 0;

    /**
     * Read the DS3231 on the expansion bus and set the system time or the
     * DS3231 as clockSyncAction() decides for \p mode. A loaded system time
     * counts as set; getLastSetTime() does not change. While the last read
     * found a DS3231, every successful setTimestamp also writes the time to it;
     * a set it missed is written by the next call.
     */
    virtual ExternalClockReading syncExternalClock(ClockSync mode) = 0;

    /**
     * Stop writing to the DS3231 until syncExternalClock finds it again.
     */
    virtual void releaseExternalClock() = 0;

    /**
     * Whether the last syncExternalClock found a DS3231 and it was not
     * released since.
     */
    virtual bool externalClockInUse() const { return false; }

    /**
     * Earliest time the clock accepts, from the firmware build date.
     */
    virtual time_t getEarliestTime() const { return 0; }

    /**
     * Set the timezone offset (standard time) in hours from UTC,
     * TZ_OFFSET_MIN_HOURS to TZ_OFFSET_MAX_HOURS; other values are ignored.
     * E.g., +1 for CET; CEST is +1 with daylight saving time on. Applied at
     * once and stored in NVS.
     */
    virtual void setTimezoneOffset(int8_t hours) = 0;

    /**
     * Get the timezone offset (standard time) in hours
     */
    virtual int8_t getTimezoneOffset() const = 0;

    /**
     * Switch daylight saving time on or off: while on, local time is
     * DST_SHIFT_HOURS ahead of the timezone offset. Applied at once and
     * stored in NVS.
     */
    virtual void setDaylightSaving(bool on) = 0;

    /**
     * Whether daylight saving time is on
     */
    virtual bool isDaylightSaving() const = 0;

    /**
     * UTC offset in effect in hours: the timezone offset plus
     * DST_SHIFT_HOURS while daylight saving time is on
     */
    int utcOffset() const { return utcOffsetHours(getTimezoneOffset(), isDaylightSaving()); }
};

// Factory function
IRtc* getRtcInstance();

} // namespace cdc::hal
