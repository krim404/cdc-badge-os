/**
 * \file
 * \brief Host unit test for the clock rules of the RTC service.
 *
 * Compiles components/cdc_hal/src/Rtc.cpp against a model of NVS and a
 * recording `settimeofday`. Covers the build-date bound (every setter refuses
 * a time before \ref cdc::hal::EARLIEST_VALID_TIME, the path NTP uses
 * included), that a successful set marks the clock as set, that setTime on an
 * unset clock leaves it unset, the field checks of setTime and setDate, the
 * `__DATE__` parser, the timezone bound when the offset is loaded from NVS,
 * the daylight saving switch and the persisted last-set time. With the
 * DS3231 driver on a register model of the expansion bus: loading the time
 * (half a second into the second read, last-load time, no last-set time), the
 * largest difference a set clock takes over, the validity bounds, the write on
 * setTimestamp only while the last read found the DS3231 and until
 * releaseExternalClock, the decision which clock to set, the write of a set the
 * DS3231 missed, also over a restart, and the sync on request in both directions.
 */

#include <sys/time.h>

static int s_setCalls = 0;
static time_t s_setTo = 0;
static suseconds_t s_setUsec = 0;
static int s_setResult = 0;

/// \brief Records the time instead of setting the clock of the host.
static int recordSettimeofday(const struct timeval* tv, const void*) {
    ++s_setCalls;
    s_setTo = tv->tv_sec;
    s_setUsec = tv->tv_usec;
    return s_setResult;
}
#define settimeofday recordSettimeofday

#include "../../../components/cdc_hal/src/Rtc.cpp"
#include "../../../components/cdc_hal/src/Ds3231.cpp"
#include "../fakes/Ds3231Model.h"

static Ds3231Model s_ds3231;

cdc::hal::II2cBus* cdc::hal::getI2cBus1() { return &s_ds3231; }

#include <unity.h>

#include <cstdlib>
#include <map>
#include <string>

using cdc::hal::ClockAction;
using cdc::hal::ClockSync;
using cdc::hal::clockSyncAction;
using cdc::hal::compileDateToUnix;
using cdc::hal::EARLIEST_VALID_TIME;
using cdc::hal::Esp32Rtc;

static constexpr time_t kDay = 86400;
/// \brief 2024-01-01 00:00 UTC.
static constexpr time_t k2024 = 1704067200;

// ---------------------------------------------------------------------------
// NVS model: one int8, uint8 or int64 per key
// ---------------------------------------------------------------------------

static std::map<std::string, int8_t> s_nvs;
static std::map<std::string, uint8_t> s_nvsU8;
static std::map<std::string, int64_t> s_nvs64;

esp_err_t nvs_open(const char*, nvs_open_mode_t, nvs_handle_t* handle) {
    *handle = 1;
    return ESP_OK;
}
void nvs_close(nvs_handle_t) {}
esp_err_t nvs_commit(nvs_handle_t) { return ESP_OK; }
esp_err_t nvs_get_i8(nvs_handle_t, const char* key, int8_t* value) {
    auto it = s_nvs.find(key);
    if (it == s_nvs.end()) return ESP_ERR_NVS_NOT_FOUND;
    *value = it->second;
    return ESP_OK;
}
esp_err_t nvs_set_i8(nvs_handle_t, const char* key, int8_t value) {
    s_nvs[key] = value;
    return ESP_OK;
}
esp_err_t nvs_get_u8(nvs_handle_t, const char* key, uint8_t* value) {
    auto it = s_nvsU8.find(key);
    if (it == s_nvsU8.end()) return ESP_ERR_NVS_NOT_FOUND;
    *value = it->second;
    return ESP_OK;
}
esp_err_t nvs_set_u8(nvs_handle_t, const char* key, uint8_t value) {
    s_nvsU8[key] = value;
    return ESP_OK;
}
esp_err_t nvs_get_i64(nvs_handle_t, const char* key, int64_t* value) {
    auto it = s_nvs64.find(key);
    if (it == s_nvs64.end()) return ESP_ERR_NVS_NOT_FOUND;
    *value = it->second;
    return ESP_OK;
}
esp_err_t nvs_set_i64(nvs_handle_t, const char* key, int64_t value) {
    s_nvs64[key] = value;
    return ESP_OK;
}

extern "C" void log_write(log_level_t, const char*, const char*, ...) {}

void setUp() {
    s_setCalls = 0;
    s_setTo = 0;
    s_setUsec = 0;
    s_setResult = 0;
    s_ds3231 = Ds3231Model();
    s_ds3231.powerOn();
    cdc::hal::s_externalStale = 0;
    s_nvs.clear();
    s_nvsU8.clear();
    s_nvs64.clear();
    setenv("TZ", "UTC0", 1);
    tzset();
}
void tearDown() {}

// ---------------------------------------------------------------------------
// __DATE__ parser and bound
// ---------------------------------------------------------------------------

void test_compile_date_parses_valid_dates(void) {
    TEST_ASSERT_EQUAL_INT64(0, compileDateToUnix("Jan  1 1970"));
    TEST_ASSERT_EQUAL_INT64(1709164800, compileDateToUnix("Feb 29 2024"));
    TEST_ASSERT_EQUAL_INT64(951868800, compileDateToUnix("Mar  1 2000"));
    TEST_ASSERT_EQUAL_INT64(1797033600, compileDateToUnix("Dec 12 2026"));
}

void test_compile_date_rejects_other_formats(void) {
    TEST_ASSERT_EQUAL_INT64(-1, compileDateToUnix(""));
    TEST_ASSERT_EQUAL_INT64(-1, compileDateToUnix("Foo 12 2026"));
    TEST_ASSERT_EQUAL_INT64(-1, compileDateToUnix("Dec 1 2026"));
    TEST_ASSERT_EQUAL_INT64(-1, compileDateToUnix("Dec 12 26"));
    TEST_ASSERT_EQUAL_INT64(-1, compileDateToUnix("Dec 12 2026 "));
    TEST_ASSERT_EQUAL_INT64(-1, compileDateToUnix("Dec 32 2026"));
    TEST_ASSERT_EQUAL_INT64(-1, compileDateToUnix("Dec  0 2026"));
}

// ---------------------------------------------------------------------------
// Single set path
// ---------------------------------------------------------------------------

void test_time_before_build_date_is_rejected(void) {
    Esp32Rtc rtc;
    TEST_ASSERT_FALSE(rtc.setTimestamp(EARLIEST_VALID_TIME - 1));
    TEST_ASSERT_FALSE(rtc.setTimestamp(0));
    TEST_ASSERT_EQUAL(0, s_setCalls);
    TEST_ASSERT_FALSE(rtc.isTimeSet());
}

void test_valid_time_sets_clock_and_flag(void) {
    Esp32Rtc rtc;
    TEST_ASSERT_TRUE(rtc.setTimestamp(EARLIEST_VALID_TIME));
    TEST_ASSERT_EQUAL(1, s_setCalls);
    TEST_ASSERT_EQUAL_INT64(EARLIEST_VALID_TIME, s_setTo);
    TEST_ASSERT_TRUE(rtc.isTimeSet());
}

void test_failed_settimeofday_leaves_clock_unset(void) {
    Esp32Rtc rtc;
    s_setResult = -1;
    TEST_ASSERT_FALSE(rtc.setTimestamp(EARLIEST_VALID_TIME + kDay));
    TEST_ASSERT_FALSE(rtc.isTimeSet());
}

/// \brief Asserts that the last written time is \p h:\p m:\p s (UTC).
static void assertTimeOfDay(int h, int m, int s) {
    struct tm t;
    gmtime_r(&s_setTo, &t);
    TEST_ASSERT_EQUAL(h, t.tm_hour);
    TEST_ASSERT_EQUAL(m, t.tm_min);
    TEST_ASSERT_EQUAL(s, t.tm_sec);
}

void test_set_time_checks_fields(void) {
    Esp32Rtc rtc;
    TEST_ASSERT_FALSE(rtc.setTime(24, 0, 0));
    TEST_ASSERT_FALSE(rtc.setTime(12, 60, 0));
    TEST_ASSERT_FALSE(rtc.setTime(12, 0, -1));
    TEST_ASSERT_EQUAL(0, s_setCalls);
}

void test_set_time_on_unset_clock_leaves_it_unset(void) {
    Esp32Rtc rtc;
    TEST_ASSERT_TRUE(rtc.setTime(12, 30, 15));
    TEST_ASSERT_EQUAL(1, s_setCalls);
    assertTimeOfDay(12, 30, 15);
    TEST_ASSERT_FALSE(rtc.isTimeSet());
}

void test_set_time_on_set_clock_keeps_it_set(void) {
    Esp32Rtc rtc;
    TEST_ASSERT_TRUE(rtc.setTimestamp(EARLIEST_VALID_TIME + kDay));
    TEST_ASSERT_TRUE(rtc.setTime(8, 5, 0));
    assertTimeOfDay(8, 5, 0);
    TEST_ASSERT_TRUE(rtc.isTimeSet());
}

void test_set_date_rejects_missing_days(void) {
    Esp32Rtc rtc;
    TEST_ASSERT_FALSE(rtc.setDate(2099, 2, 30));
    TEST_ASSERT_FALSE(rtc.setDate(2099, 13, 1));
    TEST_ASSERT_FALSE(rtc.setDate(2099, 6, 0));
    TEST_ASSERT_EQUAL(0, s_setCalls);

    TEST_ASSERT_TRUE(rtc.setDate(2099, 6, 15));
    struct tm t;
    gmtime_r(&s_setTo, &t);
    TEST_ASSERT_EQUAL(2099 - 1900, t.tm_year);
    TEST_ASSERT_EQUAL(5, t.tm_mon);
    TEST_ASSERT_EQUAL(15, t.tm_mday);
}

void test_set_date_before_build_is_rejected(void) {
    Esp32Rtc rtc;
    TEST_ASSERT_FALSE(rtc.setDate(2020, 1, 1));
    TEST_ASSERT_EQUAL(0, s_setCalls);
    TEST_ASSERT_FALSE(rtc.isTimeSet());
}

// ---------------------------------------------------------------------------
// Timezone bound
// ---------------------------------------------------------------------------

/// \brief Initializes a fresh RTC with \p stored as the NVS timezone offset.
static int8_t loadedOffset(int8_t stored) {
    s_nvs[cdc::hal::NVS_KEY_TZ] = stored;
    Esp32Rtc rtc;
    TEST_ASSERT_TRUE(rtc.init());
    return rtc.getTimezoneOffset();
}

void test_timezone_from_nvs_is_bounded(void) {
    TEST_ASSERT_EQUAL(14, loadedOffset(14));
    TEST_ASSERT_EQUAL(-12, loadedOffset(-12));
    TEST_ASSERT_EQUAL(0, loadedOffset(15));
    TEST_ASSERT_EQUAL(0, loadedOffset(-13));
    TEST_ASSERT_EQUAL(0, loadedOffset(127));
}

void test_set_timezone_ignores_out_of_range(void) {
    Esp32Rtc rtc;
    rtc.setTimezoneOffset(15);
    TEST_ASSERT_EQUAL(0, rtc.getTimezoneOffset());
    TEST_ASSERT_TRUE(s_nvs.empty());
    rtc.setTimezoneOffset(2);
    TEST_ASSERT_EQUAL(2, rtc.getTimezoneOffset());
    TEST_ASSERT_EQUAL(2, s_nvs[cdc::hal::NVS_KEY_TZ]);
}

// ---------------------------------------------------------------------------
// Daylight saving time
// ---------------------------------------------------------------------------

void test_utc_offset_adds_dst_shift(void) {
    TEST_ASSERT_EQUAL(1, cdc::hal::utcOffsetHours(1, false));
    TEST_ASSERT_EQUAL(2, cdc::hal::utcOffsetHours(1, true));
    TEST_ASSERT_EQUAL(-4, cdc::hal::utcOffsetHours(-5, true));
    TEST_ASSERT_EQUAL(15, cdc::hal::utcOffsetHours(14, true));
}

void test_dst_applies_to_local_time_and_persists(void) {
    Esp32Rtc rtc;
    rtc.setTimezoneOffset(1);
    TEST_ASSERT_EQUAL_STRING("UTC-1", getenv("TZ"));
    rtc.setDaylightSaving(true);
    TEST_ASSERT_TRUE(rtc.isDaylightSaving());
    TEST_ASSERT_EQUAL(1, rtc.getTimezoneOffset());
    TEST_ASSERT_EQUAL(2, rtc.utcOffset());
    TEST_ASSERT_EQUAL_STRING("UTC-2", getenv("TZ"));
    TEST_ASSERT_EQUAL(1, s_nvsU8[cdc::hal::NVS_KEY_DST]);

    Esp32Rtc rebooted;
    TEST_ASSERT_TRUE(rebooted.init());
    TEST_ASSERT_TRUE(rebooted.isDaylightSaving());
    TEST_ASSERT_EQUAL_STRING("UTC-2", getenv("TZ"));

    rebooted.setDaylightSaving(false);
    TEST_ASSERT_EQUAL(0, s_nvsU8[cdc::hal::NVS_KEY_DST]);
    TEST_ASSERT_EQUAL_STRING("UTC-1", getenv("TZ"));
}

void test_dst_turns_zero_offset_into_utc_plus_one(void) {
    Esp32Rtc rtc;
    rtc.setDaylightSaving(true);
    TEST_ASSERT_EQUAL_STRING("UTC-1", getenv("TZ"));
    rtc.setDaylightSaving(false);
    TEST_ASSERT_EQUAL_STRING("UTC0", getenv("TZ"));
}

// ---------------------------------------------------------------------------
// Last-set time
// ---------------------------------------------------------------------------

void test_last_set_time_follows_set_clock_only(void) {
    Esp32Rtc rtc;
    TEST_ASSERT_EQUAL_INT64(0, rtc.getLastSetTime());
    TEST_ASSERT_FALSE(rtc.setTimestamp(EARLIEST_VALID_TIME - 1));
    TEST_ASSERT_TRUE(rtc.setTime(12, 0, 0));
    TEST_ASSERT_EQUAL_INT64(0, rtc.getLastSetTime());
    TEST_ASSERT_TRUE(s_nvs64.empty());

    TEST_ASSERT_TRUE(rtc.setTimestamp(EARLIEST_VALID_TIME + kDay));
    TEST_ASSERT_EQUAL_INT64(EARLIEST_VALID_TIME + kDay, rtc.getLastSetTime());
    TEST_ASSERT_TRUE(rtc.setDate(2099, 6, 15));
    TEST_ASSERT_EQUAL_INT64(s_setTo, rtc.getLastSetTime());
    TEST_ASSERT_EQUAL_INT64(s_setTo, s_nvs64[cdc::hal::NVS_KEY_LAST_SET]);
}

void test_last_set_time_survives_restart(void) {
    {
        Esp32Rtc rtc;
        TEST_ASSERT_TRUE(rtc.setTimestamp(EARLIEST_VALID_TIME + kDay));
    }
    Esp32Rtc rebooted;
    TEST_ASSERT_TRUE(rebooted.init());
    TEST_ASSERT_EQUAL_INT64(EARLIEST_VALID_TIME + kDay, rebooted.getLastSetTime());
}

// ---------------------------------------------------------------------------
// DS3231 on the expansion bus
// ---------------------------------------------------------------------------

/// \brief Sets the DS3231 model to \p t through the driver.
static void setDs3231(time_t t) {
    struct tm utc;
    gmtime_r(&t, &utc);
    TEST_ASSERT_TRUE(cdc::hal::Ds3231(s_ds3231).write(utc));
}

/// \brief Time the DS3231 model holds.
static time_t ds3231Time() {
    cdc::hal::Ds3231::Reading r;
    TEST_ASSERT_TRUE(cdc::hal::Ds3231(s_ds3231).read(r) == cdc::hal::Ds3231::ReadResult::Ok);
    return cdc::hal::unixFromUtc(r.utc);
}

void test_external_absent_is_not_found(void) {
    s_ds3231.present = false;
    Esp32Rtc rtc;
    const auto r = rtc.syncExternalClock(ClockSync::Correct);
    TEST_ASSERT_FALSE(r.found);
    TEST_ASSERT_FALSE(r.loaded);
    TEST_ASSERT_EQUAL_INT(0, s_setCalls);
}

void test_external_load_sets_clock_mid_second(void) {
    const time_t t = EARLIEST_VALID_TIME + kDay + 7;
    setDs3231(t);
    Esp32Rtc rtc;
    const auto r = rtc.syncExternalClock(ClockSync::Correct);
    TEST_ASSERT_TRUE(r.found);
    TEST_ASSERT_TRUE(r.valid);
    TEST_ASSERT_TRUE(r.loaded);
    TEST_ASSERT_EQUAL_INT64(t, r.time);
    TEST_ASSERT_EQUAL_INT64(0, r.drift);
    TEST_ASSERT_EQUAL_INT64(t, r.lastSync);
    TEST_ASSERT_EQUAL_INT64(t, s_setTo);
    TEST_ASSERT_EQUAL_INT(500000, static_cast<int>(s_setUsec));
    TEST_ASSERT_TRUE(rtc.isTimeSet());
    TEST_ASSERT_EQUAL_INT64(0, rtc.getLastSetTime());
    TEST_ASSERT_EQUAL_INT64(t, rtc.syncExternalClock(ClockSync::Check).lastSync);
}

void test_external_check_corrects_a_set_clock_from_5_seconds_on(void) {
    Esp32Rtc rtc;
    TEST_ASSERT_TRUE(rtc.init());  // the host clock is set
    setDs3231(rtc.getTimestamp() + 2);
    const auto kept = rtc.syncExternalClock(ClockSync::Check);
    TEST_ASSERT_TRUE(kept.valid);
    TEST_ASSERT_FALSE(kept.loaded);
    TEST_ASSERT_INT64_WITHIN(1, 2, kept.drift);
    TEST_ASSERT_EQUAL_INT(0, s_setCalls);
    setDs3231(rtc.getTimestamp() + 60);
    TEST_ASSERT_TRUE(rtc.syncExternalClock(ClockSync::Check).loaded);
    TEST_ASSERT_EQUAL_INT(1, s_setCalls);
}

void test_external_far_from_a_set_clock_is_not_loaded(void) {
    using cdc::hal::MAX_DRIFT_CORRECTION_S;
    TEST_ASSERT_TRUE(cdc::hal::driftCorrectable(MAX_DRIFT_CORRECTION_S));
    TEST_ASSERT_TRUE(cdc::hal::driftCorrectable(-MAX_DRIFT_CORRECTION_S));
    TEST_ASSERT_FALSE(cdc::hal::driftCorrectable(-3600));  // module set to local time in UTC+1

    Esp32Rtc rtc;
    TEST_ASSERT_TRUE(rtc.syncExternalClock(ClockSync::Check).found);
    TEST_ASSERT_TRUE(rtc.setTimestamp(EARLIEST_VALID_TIME + kDay));
    s_setCalls = 0;
    const time_t now = rtc.getTimestamp();
    setDs3231(now + kDay);
    auto r = rtc.syncExternalClock(ClockSync::Correct);
    TEST_ASSERT_TRUE(r.valid);
    TEST_ASSERT_FALSE(r.loaded);
    TEST_ASSERT_EQUAL_INT(0, s_setCalls);

    setDs3231(now + MAX_DRIFT_CORRECTION_S / 2);
    r = rtc.syncExternalClock(ClockSync::Correct);
    TEST_ASSERT_TRUE(r.loaded);
    TEST_ASSERT_EQUAL_INT(1, s_setCalls);
}

void test_external_invalid_times_are_not_loaded(void) {
    Esp32Rtc rtc;
    auto r = rtc.syncExternalClock(ClockSync::Correct);  // power-on: oscillator stop flag set
    TEST_ASSERT_TRUE(r.found);
    TEST_ASSERT_FALSE(r.valid);

    setDs3231(EARLIEST_VALID_TIME - kDay);
    r = rtc.syncExternalClock(ClockSync::Correct);
    TEST_ASSERT_FALSE(r.valid);

    setDs3231(cdc::hal::LATEST_EXTERNAL_TIME + kDay);
    r = rtc.syncExternalClock(ClockSync::Correct);
    TEST_ASSERT_FALSE(r.valid);
    TEST_ASSERT_EQUAL_INT(0, s_setCalls);
}

void test_set_timestamp_writes_found_clock_until_released(void) {
    Esp32Rtc rtc;
    TEST_ASSERT_TRUE(rtc.setTimestamp(EARLIEST_VALID_TIME + kDay));
    TEST_ASSERT_EQUAL_UINT(0, s_ds3231.reads + s_ds3231.writes);

    TEST_ASSERT_TRUE(rtc.syncExternalClock(ClockSync::Check).found);
    const time_t t = EARLIEST_VALID_TIME + 2 * kDay;
    TEST_ASSERT_TRUE(rtc.setTimestamp(t));
    TEST_ASSERT_EQUAL_INT64(t, ds3231Time());

    rtc.releaseExternalClock();
    const unsigned writes = s_ds3231.writes;
    TEST_ASSERT_TRUE(rtc.setTimestamp(t + kDay));
    TEST_ASSERT_EQUAL_UINT(writes, s_ds3231.writes);
}

void test_failed_write_counts_clock_as_gone(void) {
    Esp32Rtc rtc;
    TEST_ASSERT_TRUE(rtc.syncExternalClock(ClockSync::Check).found);
    s_ds3231.present = false;
    TEST_ASSERT_TRUE(rtc.setTimestamp(EARLIEST_VALID_TIME + kDay));
    s_ds3231.present = true;
    const unsigned writes = s_ds3231.writes;
    TEST_ASSERT_TRUE(rtc.setTimestamp(EARLIEST_VALID_TIME + 2 * kDay));
    TEST_ASSERT_EQUAL_UINT(writes, s_ds3231.writes);
}

void test_sync_action_table(void) {
    constexpr time_t kFar = cdc::hal::MAX_DRIFT_CORRECTION_S + 1;
    const struct {
        ClockSync mode;
        bool systemSet, valid, stale;
        time_t drift;
        ClockAction action;
    } rows[] = {
        {ClockSync::Check, false, true, false, kFar, ClockAction::LoadSystem},
        {ClockSync::Check, false, true, true, kFar, ClockAction::LoadSystem},
        {ClockSync::Check, false, false, true, 0, ClockAction::None},
        {ClockSync::Check, true, true, false, 4, ClockAction::None},
        {ClockSync::Check, true, true, false, -4, ClockAction::None},
        {ClockSync::Check, true, true, false, 5, ClockAction::LoadSystem},
        {ClockSync::Check, true, true, false, -5, ClockAction::LoadSystem},
        {ClockSync::Check, true, true, false, kFar, ClockAction::None},
        {ClockSync::Check, true, true, false, -kFar, ClockAction::None},
        {ClockSync::Check, true, true, true, 5, ClockAction::StoreExternal},
        {ClockSync::Check, true, false, false, 0, ClockAction::None},
        {ClockSync::Check, true, false, true, 0, ClockAction::StoreExternal},
        {ClockSync::Correct, true, true, false, 1, ClockAction::LoadSystem},
        {ClockSync::Correct, true, true, false, -5, ClockAction::LoadSystem},
        {ClockSync::Correct, true, true, false, kFar, ClockAction::None},
        {ClockSync::Correct, true, true, false, -kFar, ClockAction::None},
        {ClockSync::Correct, true, true, true, 5, ClockAction::StoreExternal},
        {ClockSync::Correct, true, false, false, 0, ClockAction::None},
        {ClockSync::Load, true, true, true, kFar, ClockAction::LoadSystem},
        {ClockSync::Load, true, false, false, 0, ClockAction::None},
        {ClockSync::Store, true, false, false, 0, ClockAction::StoreExternal},
        {ClockSync::Store, false, true, true, 0, ClockAction::None},
    };
    int i = 0;
    for (const auto& r : rows) {
        TEST_ASSERT_EQUAL_INT_MESSAGE(
            static_cast<int>(r.action),
            static_cast<int>(clockSyncAction(r.mode, r.systemSet, r.valid, r.stale, r.drift)),
            std::to_string(i++).c_str());
    }
}

/// \brief Asserts that the DS3231 model holds the time of the host clock.
static void assertDs3231HoldsNow(const Esp32Rtc& rtc) {
    TEST_ASSERT_INT64_WITHIN(2, rtc.getTimestamp(), ds3231Time());
}

void test_set_the_external_clock_missed_is_written_once(void) {
    Esp32Rtc rtc;
    TEST_ASSERT_TRUE(rtc.setTimestamp(EARLIEST_VALID_TIME + kDay));  // not attached yet
    setDs3231(rtc.getTimestamp() + kDay);
    s_setCalls = 0;
    const unsigned writes = s_ds3231.writes;
    const auto r = rtc.syncExternalClock(ClockSync::Check);
    TEST_ASSERT_TRUE(r.stored);
    TEST_ASSERT_EQUAL_INT64(0, r.drift);
    TEST_ASSERT_NOT_EQUAL(0, r.lastSync);
    assertDs3231HoldsNow(rtc);
    TEST_ASSERT_FALSE(rtc.syncExternalClock(ClockSync::Check).stored);
    TEST_ASSERT_EQUAL_UINT(writes + 1, s_ds3231.writes);
    TEST_ASSERT_EQUAL_INT(0, s_setCalls);
}

void test_missed_set_is_written_after_restart(void) {
    {
        Esp32Rtc rtc;
        TEST_ASSERT_TRUE(rtc.setTimestamp(EARLIEST_VALID_TIME + kDay));
    }
    Esp32Rtc rebooted;
    TEST_ASSERT_TRUE(rebooted.init());
    setDs3231(rebooted.getTimestamp() + kDay);
    TEST_ASSERT_TRUE(rebooted.syncExternalClock(ClockSync::Check).stored);
    assertDs3231HoldsNow(rebooted);
}

void test_attached_clock_without_time_is_set(void) {
    Esp32Rtc rtc;
    TEST_ASSERT_TRUE(rtc.init());  // the host clock is set
    TEST_ASSERT_TRUE(rtc.syncExternalClock(ClockSync::Check).stored);
    assertDs3231HoldsNow(rtc);
}

void test_load_on_request_ignores_the_drift_limit_only(void) {
    Esp32Rtc rtc;
    TEST_ASSERT_TRUE(rtc.init());
    const time_t t = rtc.getTimestamp() + 2 * kDay;
    setDs3231(t);
    TEST_ASSERT_FALSE(rtc.syncExternalClock(ClockSync::Correct).loaded);
    const auto r = rtc.syncExternalClock(ClockSync::Load);
    TEST_ASSERT_TRUE(r.loaded);
    TEST_ASSERT_EQUAL_INT64(t, s_setTo);
    TEST_ASSERT_EQUAL_INT64(0, r.drift);

    s_setCalls = 0;
    setDs3231(EARLIEST_VALID_TIME - kDay);
    TEST_ASSERT_FALSE(rtc.syncExternalClock(ClockSync::Load).loaded);
    s_ds3231.powerOn();
    TEST_ASSERT_FALSE(rtc.syncExternalClock(ClockSync::Load).loaded);
    TEST_ASSERT_EQUAL_INT(0, s_setCalls);
}

void test_store_on_request(void) {
    Esp32Rtc rtc;
    setDs3231(EARLIEST_VALID_TIME + 9 * kDay);
    const unsigned writes = s_ds3231.writes;
    TEST_ASSERT_FALSE(rtc.syncExternalClock(ClockSync::Store).stored);  // badge clock not set
    TEST_ASSERT_EQUAL_UINT(writes, s_ds3231.writes);

    TEST_ASSERT_TRUE(rtc.init());
    TEST_ASSERT_TRUE(rtc.syncExternalClock(ClockSync::Store).stored);
    assertDs3231HoldsNow(rtc);
}

void test_store_that_does_not_read_back_fails(void) {
    Esp32Rtc rtc;
    TEST_ASSERT_TRUE(rtc.init());
    setDs3231(EARLIEST_VALID_TIME + 9 * kDay);
    s_ds3231.ignoreWrites = true;
    const auto r = rtc.syncExternalClock(ClockSync::Store);
    TEST_ASSERT_TRUE(r.found);
    TEST_ASSERT_FALSE(r.stored);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_compile_date_parses_valid_dates);
    RUN_TEST(test_compile_date_rejects_other_formats);
    RUN_TEST(test_time_before_build_date_is_rejected);
    RUN_TEST(test_valid_time_sets_clock_and_flag);
    RUN_TEST(test_failed_settimeofday_leaves_clock_unset);
    RUN_TEST(test_set_time_checks_fields);
    RUN_TEST(test_set_time_on_unset_clock_leaves_it_unset);
    RUN_TEST(test_set_time_on_set_clock_keeps_it_set);
    RUN_TEST(test_set_date_rejects_missing_days);
    RUN_TEST(test_set_date_before_build_is_rejected);
    RUN_TEST(test_timezone_from_nvs_is_bounded);
    RUN_TEST(test_set_timezone_ignores_out_of_range);
    RUN_TEST(test_utc_offset_adds_dst_shift);
    RUN_TEST(test_dst_applies_to_local_time_and_persists);
    RUN_TEST(test_dst_turns_zero_offset_into_utc_plus_one);
    RUN_TEST(test_last_set_time_follows_set_clock_only);
    RUN_TEST(test_last_set_time_survives_restart);
    RUN_TEST(test_external_absent_is_not_found);
    RUN_TEST(test_external_load_sets_clock_mid_second);
    RUN_TEST(test_external_check_corrects_a_set_clock_from_5_seconds_on);
    RUN_TEST(test_external_far_from_a_set_clock_is_not_loaded);
    RUN_TEST(test_external_invalid_times_are_not_loaded);
    RUN_TEST(test_set_timestamp_writes_found_clock_until_released);
    RUN_TEST(test_failed_write_counts_clock_as_gone);
    RUN_TEST(test_sync_action_table);
    RUN_TEST(test_set_the_external_clock_missed_is_written_once);
    RUN_TEST(test_missed_set_is_written_after_restart);
    RUN_TEST(test_attached_clock_without_time_is_set);
    RUN_TEST(test_load_on_request_ignores_the_drift_limit_only);
    RUN_TEST(test_store_on_request);
    RUN_TEST(test_store_that_does_not_read_back_fails);
    return UNITY_END();
}
