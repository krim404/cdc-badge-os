/**
 * \file A11yStatus.cpp
 * \brief The status line of the speech output.
 */

#include "cdc_ui/A11yStatus.h"
#include "cdc_ui/I18n.h"
#include "cdc_hal/IPowerManager.h"
#include "cdc_hal/IRtc.h"

#include <algorithm>
#include <cstdio>

namespace cdc::ui::a11y {

/// Bytes of "HH:MM" and of "YYYY-MM-DD", terminators included.
static constexpr size_t TIME_LEN = 6;
static constexpr size_t DATE_LEN = 11;

/** \brief Bytes snprintf() wrote, cut to the room it had. */
static size_t written(int len, size_t room) {
    return len > 0 ? std::min(static_cast<size_t>(len), room - 1) : 0;
}

size_t statusLine(char* out, size_t cap) {
    size_t n = 0;
    const hal::IRtc* rtc = hal::getRtcInstance();
    if (rtc && rtc->isTimeSet()) {
        char time[TIME_LEN] = "";
        char date[DATE_LEN] = "";
        rtc->getTimeStr(time, sizeof(time));
        rtc->getDateStr(date, sizeof(date));
        n = written(snprintf(out, cap, tr("core.a11y_status_clock"), time, date), cap);
    } else {
        n = written(snprintf(out, cap, "%s", tr("core.a11y_status_clock_unset")), cap);
    }
    const hal::IPowerManager* power = hal::getPowerManagerInstance();
    if (!power || !power->isBatteryPresent()) {
        n += written(snprintf(out + n, cap - n, "%s", tr("core.a11y_status_no_battery")), cap - n);
        return n;
    }
    n += written(snprintf(out + n, cap - n, tr("core.a11y_status_battery"),
                          static_cast<unsigned>(power->getBatteryPercent())),
                 cap - n);
    const hal::ChargeStatus charge = power->getChargeStatus();
    if (charge == hal::ChargeStatus::PRE_CHARGE || charge == hal::ChargeStatus::FAST_CHARGE) {
        n += written(snprintf(out + n, cap - n, "%s", tr("core.a11y_status_charging")), cap - n);
    }
    return n;
}

}  // namespace cdc::ui::a11y
