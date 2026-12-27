/**
 * \file
 * \brief Host model of IRtc whose time and date text the test sets. The test
 *        defines getRtcInstance().
 */
#pragma once

#include "cdc_hal/IRtc.h"

#include <cstdio>

/** \brief A clock that is set or not and shows the time and date the test set. */
class RtcModel : public cdc::hal::IRtc {
public:
    bool set = false;
    const char* time = "00:00";
    const char* date = "2000-01-01";

    bool init() override { return true; }
    bool start() override { return true; }
    void stop() override {}
    cdc::core::ServiceState getState() const override { return cdc::core::ServiceState::STARTED; }
    const char* getName() const override { return "rtc_model"; }
    void getTime(struct tm*) const override {}
    void getTimeStr(char* buf, size_t bufLen) const override { std::snprintf(buf, bufLen, "%s", time); }
    void getDateStr(char* buf, size_t bufLen) const override { std::snprintf(buf, bufLen, "%s", date); }
    bool setTime(int, int, int) override { return false; }
    bool setDate(int, int, int) override { return false; }
    bool setTimestamp(time_t) override { return false; }
    time_t getTimestamp() const override { return 0; }
    bool isTimeSet() const override { return set; }
    time_t getLastSetTime() const override { return 0; }
    cdc::hal::ExternalClockReading syncExternalClock(cdc::hal::ClockSync) override { return {}; }
    void releaseExternalClock() override {}
    void setTimezoneOffset(int8_t) override {}
    int8_t getTimezoneOffset() const override { return 0; }
    void setDaylightSaving(bool) override {}
    bool isDaylightSaving() const override { return false; }
};
