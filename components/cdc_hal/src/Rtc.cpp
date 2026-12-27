/**
 * ESP32-S3 Internal RTC Implementation
 *
 * Uses the system time of the ESP32-S3 (CONFIG_LIBC_TIME_SYSCALL_USE_RTC_HRT):
 * it survives light sleep, deep sleep and software resets, but not a power
 * loss. The time itself is never persisted to NVS, only the timezone offset,
 * the daylight saving switch and the time of the last successful
 * setTimestamp. Every setter writes
 * through Esp32Rtc::writeClock. setTimestamp and setDate accept no time before
 * EARLIEST_VALID_TIME and mark the clock as set; setTime on an unset clock
 * changes only the time of day and leaves it unset.
 *
 * A DS3231 on the expansion bus (I2C1) keeps the time across a power loss:
 * syncExternalClock reads it and sets one clock from the other, and every
 * successful setTimestamp (SNTP included) writes the time to it while the
 * last read found it and releaseExternalClock has not been called since. A set
 * that did not reach it is remembered over the resets the system time survives,
 * and syncExternalClock writes the system time to it once it is found.
 */

#include "cdc_hal/IRtc.h"
#include "Ds3231.h"
#include "cdc_log.h"
#include "nvs.h"
#include "esp_attr.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_clk_tree.h"
#include <sys/time.h>
#include <atomic>
#include <mutex>
#include <cstdlib>
#include <cstring>

static const char* TAG = "RTC";

namespace cdc::hal {

/**
 * \brief NVS namespace and keys of the persisted timezone offset, the daylight
 *        saving switch and the Unix time the clock was last set.
 */
static constexpr const char* NVS_NAMESPACE = "rtc";
static constexpr const char* NVS_KEY_TZ = "tz_offset";
static constexpr const char* NVS_KEY_DST = "dst";
static constexpr const char* NVS_KEY_LAST_SET = "last_set";

static constexpr int HOURS_PER_DAY = 24;
static constexpr int MINUTES_PER_HOUR = 60;
static constexpr int SECONDS_PER_MINUTE = 60;
static constexpr int TM_YEAR_BASE = 1900;
static constexpr time_t SECONDS_PER_DAY =
    static_cast<time_t>(HOURS_PER_DAY) * MINUTES_PER_HOUR * SECONDS_PER_MINUTE;

/** \brief Layout of `__DATE__`: "Mmm dd yyyy", day padded with a space. */
static constexpr int DATE_MONTH_LEN = 3;
static constexpr int DATE_DAY_POS = 4;
static constexpr int DATE_YEAR_POS = 7;
static constexpr int DATE_YEAR_DIGITS = 4;
static constexpr int DATE_LEN = DATE_YEAR_POS + DATE_YEAR_DIGITS;
static constexpr const char* MONTH_NAMES = "JanFebMarAprMayJunJulAugSepOctNovDec";
static constexpr int MONTHS_PER_YEAR = 12;
static constexpr int MAX_DAY_OF_MONTH = 31;

/**
 * \brief Days from 1970-01-01 to a date of the proleptic Gregorian calendar
 *        (days_from_civil, Howard Hinnant, "chrono-Compatible Low-Level Date
 *        Algorithms").
 * \param y Year.
 * \param m Month, 1 to 12.
 * \param d Day of the month, 1 to 31.
 */
static constexpr int64_t daysFromCivil(int64_t y, int64_t m, int64_t d) {
    y -= (m <= 2) ? 1 : 0;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const int64_t yoe = y - era * 400;
    const int64_t doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

/** \brief Value of the decimal digit \p c, or -1 if \p c is not a digit. */
static constexpr int digitValue(char c) {
    return (c >= '0' && c <= '9') ? c - '0' : -1;
}

/** \brief Month 1 to 12 of the abbreviation at \p text, or 0 if none. */
static constexpr int monthFromAbbrev(const char* text) {
    for (int m = 0; m < MONTHS_PER_YEAR; ++m) {
        bool same = true;
        for (int i = 0; i < DATE_MONTH_LEN && same; ++i) {
            same = text[i] == MONTH_NAMES[m * DATE_MONTH_LEN + i];
        }
        if (same) return m + 1;
    }
    return 0;
}

/**
 * \brief Converts a date in `__DATE__` format to the Unix time of 00:00 UTC
 *        on that day.
 * \return Unix time, or -1 if \p date is not in that format.
 */
static constexpr time_t compileDateToUnix(const char* date) {
    const int month = monthFromAbbrev(date);
    if (month == 0 || date[DATE_MONTH_LEN] != ' ') return -1;
    const int tens = date[DATE_DAY_POS] == ' ' ? 0 : digitValue(date[DATE_DAY_POS]);
    const int ones = tens < 0 ? -1 : digitValue(date[DATE_DAY_POS + 1]);
    if (ones < 0 || date[DATE_YEAR_POS - 1] != ' ') return -1;
    int year = 0;
    for (int i = DATE_YEAR_POS; i < DATE_LEN; ++i) {
        const int v = digitValue(date[i]);
        if (v < 0) return -1;
        year = year * 10 + v;
    }
    const int day = tens * 10 + ones;
    if (date[DATE_LEN] != '\0' || day < 1 || day > MAX_DAY_OF_MONTH) return -1;
    return static_cast<time_t>(daysFromCivil(year, month, day)) * SECONDS_PER_DAY;
}

static_assert(compileDateToUnix(__DATE__) > 0, "__DATE__ is not in \"Mmm dd yyyy\" format");

/**
 * \brief Earliest time the clock accepts: one day before the build date, as
 *        `__DATE__` is the local date of the build machine.
 */
static constexpr time_t EARLIEST_VALID_TIME = compileDateToUnix(__DATE__) - SECONDS_PER_DAY;

/** \brief Latest DS3231 time taken as valid: \ref EXTERNAL_YEARS_AHEAD years after \ref EARLIEST_VALID_TIME. */
static constexpr time_t EXTERNAL_YEARS_AHEAD = 50;
static constexpr time_t DAYS_PER_YEAR = 365;
static constexpr time_t LATEST_EXTERNAL_TIME =
    EARLIEST_VALID_TIME + EXTERNAL_YEARS_AHEAD * DAYS_PER_YEAR * SECONDS_PER_DAY;

/**
 * \brief Fraction added to a DS3231 time when it is loaded: the DS3231 counts
 *        whole seconds, so the true time lies anywhere in the second read.
 */
static constexpr suseconds_t EXTERNAL_LOAD_USEC = 500000;

/** \brief Largest difference between a time written to the DS3231 and the time read back, seconds. */
static constexpr time_t STORE_TOLERANCE_S = 2;

/** \brief Value of \ref s_externalStale while the DS3231 lacks the last set of the badge clock. */
static constexpr uint32_t EXTERNAL_STALE_MAGIC = 0x52544353;
RTC_NOINIT_ATTR static uint32_t s_externalStale;

/** \brief Unix time of a UTC date and time of day. */
static time_t unixFromUtc(const struct tm& utc) {
    const time_t days = static_cast<time_t>(
        daysFromCivil(utc.tm_year + TM_YEAR_BASE, utc.tm_mon + 1, utc.tm_mday));
    return days * SECONDS_PER_DAY +
           (static_cast<time_t>(utc.tm_hour) * MINUTES_PER_HOUR + utc.tm_min) * SECONDS_PER_MINUTE +
           utc.tm_sec;
}

/** \brief The expansion bus with its driver installed, or nullptr. */
static II2cBus* expansionBus() {
    II2cBus* bus = getI2cBus1();
    return (bus && bus->init()) ? bus : nullptr;
}

class Esp32Rtc : public IRtc {
public:
    Esp32Rtc() = default;

    // IService implementation
    bool init() override;
    bool start() override { state_ = core::ServiceState::STARTED; return true; }
    void stop() override { state_ = core::ServiceState::STOPPED; }
    core::ServiceState getState() const override { return state_; }
    const char* getName() const override { return "rtc"; }

    // IRtc implementation
    void getTime(struct tm* timeinfo) const override;
    void getTimeStr(char* buf, size_t bufLen) const override;
    void getDateStr(char* buf, size_t bufLen) const override;
    bool setTime(int hour, int minute, int second) override;
    bool setDate(int year, int month, int day) override;
    bool setTimestamp(time_t timestamp) override;
    time_t getTimestamp() const override;
    bool isTimeSet() const override { return timeIsSet_.load(); }
    time_t getLastSetTime() const override { return lastSet_.load(); }
    ExternalClockReading syncExternalClock(ClockSync mode) override;
    void releaseExternalClock() override { externalFound_ = false; }
    bool externalClockInUse() const override { return externalFound_; }
    time_t getEarliestTime() const override { return EARLIEST_VALID_TIME; }
    void setTimezoneOffset(int8_t hours) override;
    int8_t getTimezoneOffset() const override { return tzOffset_; }
    void setDaylightSaving(bool on) override;
    bool isDaylightSaving() const override { return dst_; }

private:
    bool writeClock(time_t timestamp, suseconds_t usec);
    void loadFromNvs();
    void applyTimezone();
    bool saveExternalClock(time_t timestamp);

    core::ServiceState state_ = core::ServiceState::UNINITIALIZED;
    std::atomic<bool> timeIsSet_{false};
    std::atomic<time_t> lastSet_{0};
    std::atomic<bool> externalFound_{false};
    std::atomic<time_t> externalSynced_{0};
    std::mutex setMutex_;  ///< Serializes setTimestamp and syncExternalClock.
    int8_t tzOffset_ = 0;  // Hours from UTC, standard time
    bool dst_ = false;
};

/**
 * \brief Initializes RTC service and timezone context.
 * \return `true` if initialization succeeded.
 */
bool Esp32Rtc::init() {
    if (state_ != core::ServiceState::UNINITIALIZED) {
        return state_ == core::ServiceState::INITIALIZED ||
               state_ == core::ServiceState::STARTED;
    }

    LOG_I(TAG, "Initializing ESP32-S3 internal RTC");

    esp_reset_reason_t reset_reason = esp_reset_reason();
    int64_t rtc_us = esp_timer_get_time();
    uint32_t rtc_clk_hz = 0;
    esp_clk_tree_src_get_freq_hz(SOC_MOD_CLK_RTC_SLOW,
                                  ESP_CLK_TREE_SRC_FREQ_PRECISION_CACHED,
                                  &rtc_clk_hz);
    LOG_W(TAG, "boot diag: reset=%d esp_timer=%lld us RTC_SLOW=%lu Hz",
          static_cast<int>(reset_reason), (long long)rtc_us,
          (unsigned long)rtc_clk_hz);

    loadFromNvs();
    applyTimezone();

    time_t now;
    time(&now);
    struct tm timeinfo;
    localtime_r(&now, &timeinfo);

    LOG_W(TAG, "boot RTC: %04d-%02d-%02d %02d:%02d (ts=%ld)",
             timeinfo.tm_year + 1900, timeinfo.tm_mon + 1, timeinfo.tm_mday,
             timeinfo.tm_hour, timeinfo.tm_min, (long)now);

    timeIsSet_ = now >= EARLIEST_VALID_TIME;
    if (timeIsSet_) {
        LOG_I(TAG, "RTC time valid");
    } else {
        LOG_I(TAG, "RTC time not set - use NTP or SET_TIME command");
    }

    state_ = core::ServiceState::INITIALIZED;
    return true;
}

/**
 * \brief Reads current local time into `tm`.
 * \param timeinfo Output time structure.
 * \return void
 */
void Esp32Rtc::getTime(struct tm* timeinfo) const {
    if (!timeinfo) return;
    time_t now;
    time(&now);
    localtime_r(&now, timeinfo);
}

/**
 * \brief Formats current time as `HH:MM`.
 * \param buf Output character buffer.
 * \param bufLen Size of output buffer.
 * \return void
 */
void Esp32Rtc::getTimeStr(char* buf, size_t bufLen) const {
    if (!buf || bufLen < 6) return;
    struct tm timeinfo;
    getTime(&timeinfo);
    strftime(buf, bufLen, "%H:%M", &timeinfo);
}

/**
 * \brief Formats current date as `YYYY-MM-DD`.
 * \param buf Output character buffer.
 * \param bufLen Size of output buffer.
 * \return void
 */
void Esp32Rtc::getDateStr(char* buf, size_t bufLen) const {
    if (!buf || bufLen < 11) return;
    struct tm timeinfo;
    getTime(&timeinfo);
    strftime(buf, bufLen, "%Y-%m-%d", &timeinfo);
}

/**
 * \brief Sets the local time of day, keeping the date. On an unset clock the
 *        date is not known: only the time of day changes and the clock stays
 *        unset until setDate or setTimestamp supply a date.
 * \param hour Hour, 0 to 23.
 * \param minute Minute, 0 to 59.
 * \param second Second, 0 to 59.
 * \return `true` if the clock was set.
 */
bool Esp32Rtc::setTime(int hour, int minute, int second) {
    if (hour < 0 || hour >= HOURS_PER_DAY || minute < 0 || minute >= MINUTES_PER_HOUR ||
        second < 0 || second >= SECONDS_PER_MINUTE) {
        return false;
    }
    const bool dateKnown = isTimeSet();
    struct tm timeinfo;
    getTime(&timeinfo);
    timeinfo.tm_hour = hour;
    timeinfo.tm_min = minute;
    timeinfo.tm_sec = second;
    timeinfo.tm_isdst = -1;
    const time_t t = mktime(&timeinfo);
    return dateKnown ? setTimestamp(t) : writeClock(t, 0);
}

/**
 * \brief Sets the local date, keeping the time of day.
 * \param year Year.
 * \param month Month, 1 to 12.
 * \param day Day of the month; must exist in that month.
 * \return `true` if the clock was set.
 */
bool Esp32Rtc::setDate(int year, int month, int day) {
    struct tm timeinfo;
    getTime(&timeinfo);
    timeinfo.tm_year = year - TM_YEAR_BASE;
    timeinfo.tm_mon = month - 1;
    timeinfo.tm_mday = day;
    timeinfo.tm_isdst = -1;
    const time_t t = mktime(&timeinfo);
    if (timeinfo.tm_year != year - TM_YEAR_BASE || timeinfo.tm_mon != month - 1 ||
        timeinfo.tm_mday != day) {
        return false;
    }
    return setTimestamp(t);
}

/**
 * \brief Sets the clock from a Unix timestamp, marks it as set and persists
 *        \p timestamp as the last-set time.
 * \param timestamp Unix time; rejected if before \ref EARLIEST_VALID_TIME.
 * \return `true` if the clock was set.
 */
bool Esp32Rtc::setTimestamp(time_t timestamp) {
    if (timestamp < EARLIEST_VALID_TIME) {
        LOG_W(TAG, "Rejected time %lld: before the firmware build date",
              static_cast<long long>(timestamp));
        return false;
    }
    std::lock_guard<std::mutex> lock(setMutex_);
    if (!writeClock(timestamp, 0)) return false;
    timeIsSet_ = true;
    lastSet_ = timestamp;
    saveExternalClock(timestamp);

    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_set_i64(nvs, NVS_KEY_LAST_SET, static_cast<int64_t>(timestamp));
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }
    if (err != ESP_OK) LOG_W(TAG, "Last-set time not stored (%d)", static_cast<int>(err));
    return true;
}

/**
 * \brief Reads the DS3231 on the expansion bus and sets the clock that
 *        clockSyncAction() names for \p mode.
 */
ExternalClockReading Esp32Rtc::syncExternalClock(ClockSync mode) {
    std::lock_guard<std::mutex> lock(setMutex_);
    ExternalClockReading result;
    II2cBus* bus = expansionBus();
    Ds3231::Reading reading;
    const Ds3231::ReadResult read =
        bus ? Ds3231(*bus).read(reading) : Ds3231::ReadResult::NotFound;
    result.found = read != Ds3231::ReadResult::NotFound;
    const bool attached = result.found && !externalFound_;
    externalFound_ = result.found;
    result.lastSync = externalSynced_;
    if (!result.found) return result;
    result.temperatureQuarters = reading.temperatureQuarters;
    const time_t now = getTimestamp();
    if (read == Ds3231::ReadResult::Ok) {
        result.time = unixFromUtc(reading.utc);
        result.valid = result.time >= EARLIEST_VALID_TIME && result.time <= LATEST_EXTERNAL_TIME;
        result.drift = result.time - now;
    }
    const bool stale = s_externalStale == EXTERNAL_STALE_MAGIC || (attached && !result.valid);
    switch (clockSyncAction(mode, timeIsSet_, result.valid, stale, result.drift)) {
        case ClockAction::LoadSystem:
            if (!writeClock(result.time, EXTERNAL_LOAD_USEC)) break;
            timeIsSet_ = true;
            s_externalStale = 0;
            externalSynced_ = result.time;
            result.loaded = true;
            LOG_I(TAG, "System time loaded from DS3231");
            break;
        case ClockAction::StoreExternal:
            if (!saveExternalClock(now)) break;
            result.time = now;
            result.valid = true;
            result.stored = true;
            break;
        case ClockAction::None:
            break;
    }
    if (result.loaded || result.stored) {
        result.drift = 0;
        result.lastSync = externalSynced_;
    }
    return result;
}

/**
 * \brief Writes \p timestamp to the DS3231 the last read found and reads it
 *        back; a failed write counts it as gone. Until a write succeeds, the
 *        DS3231 counts as stale.
 * \return `true` if the DS3231 holds \p timestamp.
 */
bool Esp32Rtc::saveExternalClock(time_t timestamp) {
    s_externalStale = EXTERNAL_STALE_MAGIC;
    if (!externalFound_) return false;
    II2cBus* bus = expansionBus();
    struct tm utc;
    if (!bus || !gmtime_r(&timestamp, &utc)) return false;
    Ds3231 clock(*bus);
    Ds3231::Reading written;
    externalFound_ = clock.write(utc) && clock.read(written) == Ds3231::ReadResult::Ok &&
                     std::llabs(unixFromUtc(written.utc) - timestamp) <= STORE_TOLERANCE_S;
    if (!externalFound_) {
        LOG_W(TAG, "DS3231 not set");
        return false;
    }
    s_externalStale = 0;
    externalSynced_ = timestamp;
    LOG_I(TAG, "DS3231 set");
    return true;
}

/**
 * \brief Writes \p timestamp plus \p usec microseconds to the system time
 *        without changing whether the clock counts as set.
 * \return `true` if the system time was written.
 */
bool Esp32Rtc::writeClock(time_t timestamp, suseconds_t usec) {
    struct timeval tv = { .tv_sec = timestamp, .tv_usec = usec };
    if (settimeofday(&tv, nullptr) != 0) {
        LOG_E(TAG, "settimeofday failed");
        return false;
    }

    struct tm timeinfo;
    localtime_r(&timestamp, &timeinfo);
    LOG_I(TAG, "Timestamp set: %04d-%02d-%02d %02d:%02d:%02d",
             timeinfo.tm_year + TM_YEAR_BASE, timeinfo.tm_mon + 1, timeinfo.tm_mday,
             timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec);
    return true;
}

/**
 * \brief Returns current UNIX timestamp.
 * \return Current UNIX timestamp.
 */
time_t Esp32Rtc::getTimestamp() const {
    time_t now;
    time(&now);
    return now;
}

/**
 * \brief Sets timezone offset and persists it.
 * \param hours Timezone offset from UTC.
 * \return void
 */
void Esp32Rtc::setTimezoneOffset(int8_t hours) {
    if (!isValidTimezoneOffset(hours)) {
        LOG_W(TAG, "Invalid timezone offset: %d", hours);
        return;
    }

    tzOffset_ = hours;
    applyTimezone();

    // Save to NVS
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_i8(nvs, NVS_KEY_TZ, tzOffset_);
        nvs_commit(nvs);
        nvs_close(nvs);
    }

    LOG_I(TAG, "Timezone set to UTC%+d", hours);
}

/**
 * \brief Switches daylight saving time and persists the switch.
 * \param on Whether daylight saving time is on.
 */
void Esp32Rtc::setDaylightSaving(bool on) {
    dst_ = on;
    applyTimezone();

    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs) == ESP_OK) {
        if (nvs_set_u8(nvs, NVS_KEY_DST, on ? 1 : 0) != ESP_OK || nvs_commit(nvs) != ESP_OK) {
            LOG_W(TAG, "Daylight saving switch not stored");
        }
        nvs_close(nvs);
    }

    LOG_I(TAG, "Daylight saving time %s", on ? "on" : "off");
}

/**
 * \brief Loads the timezone offset and the last-set time from NVS.
 * \return void
 */
void Esp32Rtc::loadFromNvs() {
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK) {
        int8_t tz = 0;
        if (nvs_get_i8(nvs, NVS_KEY_TZ, &tz) == ESP_OK) {
            if (isValidTimezoneOffset(tz)) {
                tzOffset_ = tz;
            } else {
                LOG_W(TAG, "Ignoring invalid timezone offset %d", tz);
            }
        }
        uint8_t dst = 0;
        if (nvs_get_u8(nvs, NVS_KEY_DST, &dst) == ESP_OK) {
            dst_ = dst != 0;
        }
        int64_t lastSet = 0;
        if (nvs_get_i64(nvs, NVS_KEY_LAST_SET, &lastSet) == ESP_OK) {
            lastSet_ = static_cast<time_t>(lastSet);
        }
        nvs_close(nvs);
    }
}

/**
 * \brief Applies the UTC offset in effect (timezone offset plus daylight
 *        saving time) to the C runtime environment.
 * \return void
 */
void Esp32Rtc::applyTimezone() {
    // POSIX TZ "UTC<offset>" counts hours west of UTC: UTC+2 is TZ=UTC-2.
    const int offset = utcOffsetHours(tzOffset_, dst_);
    char tz[16];
    if (offset == 0) {
        snprintf(tz, sizeof(tz), "UTC0");
    } else {
        snprintf(tz, sizeof(tz), "UTC%+d", -offset);
    }
    setenv("TZ", tz, 1);
    tzset();
}

/**
 * \brief Singleton RTC implementation instance.
 */
static Esp32Rtc g_rtc;

/**
 * \brief Returns the singleton RTC service instance.
 * \return Pointer to the global `IRtc` implementation.
 */
IRtc* getRtcInstance() {
    return &g_rtc;
}

} // namespace cdc::hal
