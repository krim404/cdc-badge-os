#include "mod_rtc/RtcModule.h"
#include "cdc_core/ModuleRegistry.h"
#include "cdc_os_ui/FeedbackPresenter.h"
#include "cdc_ui/I18n.h"
#include "cdc_views/InfoView.h"
#include "cdc_views/ToastView.h"
#include "cdc_log.h"
#include <cstdio>
#include <cstdlib>
#include <iterator>

static const char* TAG = "RTCMOD";

namespace cdc::mod_rtc {

constexpr ui::I18nEntry kStrings[] = {
    {"mod_rtc.title",       "RTC"},
    {"mod_rtc.found",       "RTC (DS3231) found"},
    {"mod_rtc.lost",        "RTC (DS3231) disconnected"},
    {"mod_rtc.valid",       "Time valid"},
    {"mod_rtc.not_set",     "No valid time: set the clock or sync over NTP"},
    {"mod_rtc.temperature", "Temperature"},
    {"mod_rtc.drift",       "Deviation"},
    {"mod_rtc.last_sync",   "Last sync"},
    {"mod_rtc.never",       "never"},
};

/** \brief Display time of the found and lost toasts. */
static constexpr uint16_t NOTICE_MS = 2500;
static constexpr uint8_t MENU_PRIORITY = 121;
static constexpr int QUARTERS_PER_DEGREE = 4;
static constexpr int HUNDREDTHS_PER_QUARTER = 25;

static ui::InfoView s_infoView;
static char s_infoText[256];

static ui::IView* getInfoView() {
    RtcModule::instance().describe(s_infoText, sizeof(s_infoText));
    s_infoView.init(ui::tr("mod_rtc.title"), s_infoText);
    return &s_infoView;
}

static bool isMenuVisible() {
    return RtcModule::instance().isFound();
}

RtcModule& RtcModule::instance() {
    static RtcModule inst;
    return inst;
}

bool RtcModule::init() {
    ui::I18n::instance().registerEnglishTable(kStrings, std::size(kStrings));
    core::ModuleRegistry::instance().registerModule(this);
    state_ = core::ServiceState::INITIALIZED;
    return true;
}

/** \brief Loads the system time from the DS3231 when it is not set. */
bool RtcModule::start() {
    if (!core::ModuleBase::start()) return false;
    if (hal::IRtc* rtc = hal::getRtcInstance()) {
        reading_ = rtc->syncExternalClock(!rtc->isTimeSet());
        found_ = reading_.found;
    }
    return true;
}

void RtcModule::stop() {
    if (hal::IRtc* rtc = hal::getRtcInstance()) rtc->releaseExternalClock();
    found_ = false;
    checked_ = false;
    notice_ = Notice::None;
    core::ModuleBase::stop();
}

uint8_t RtcModule::getMenuItems(core::ModuleMenuItem* items, uint8_t maxItems) {
    if (!items || maxItems == 0) return 0;
    items[0] = {
        ui::tr("mod_rtc.title"),
        MENU_PRIORITY,
        getInfoView,
        isMenuVisible,
        getName(),
        core::MenuLocation::TOOLS_MENU,
        nullptr,
        "tool.rtc"
    };
    return 1;
}

void RtcModule::onTick(uint32_t nowMs) {
    if (state_ != core::ServiceState::STARTED || core::ModuleRegistry::instance().isLocked()) {
        return;
    }
    if (checkDue(checked_, nowMs, lastCheckMs_)) check(nowMs);
    if (notice_ != Notice::None && ui::noticeScreenFree()) presentNotice();
}

/**
 * \brief Reads the DS3231 and loads the system time from it when the system
 *        time is not set, or when the daily drift correction is due and the
 *        difference is within \ref MAX_DRIFT_CORRECTION_S.
 */
void RtcModule::check(uint32_t nowMs) {
    hal::IRtc* rtc = hal::getRtcInstance();
    if (!rtc) return;
    checked_ = true;
    lastCheckMs_ = nowMs;

    const bool driftDue = driftSyncDue(found_, nowMs, lastLoadMs_);
    const bool systemSet = rtc->isTimeSet();
    const time_t systemTime = rtc->getTimestamp();
    reading_ = rtc->syncExternalClock(!systemSet);

    driftKnown_ = systemSet && reading_.valid;
    drift_ = driftKnown_ ? reading_.time - systemTime : 0;
    if (driftDue && driftKnown_) {
        lastLoadMs_ = nowMs;
        if (driftCorrectable(drift_)) {
            reading_ = rtc->syncExternalClock(true);
        } else {
            LOG_W(TAG, "DS3231 differs by %lld s, not loaded", static_cast<long long>(drift_));
        }
    }

    if (reading_.found != found_) {
        found_ = reading_.found;
        notice_ = found_ ? Notice::Found : Notice::Lost;
        lastLoadMs_ = nowMs;
        LOG_I(TAG, "DS3231 %s", found_ ? "found" : "lost");
    }
    if (reading_.loaded) lastLoadMs_ = nowMs;
}

void RtcModule::presentNotice() {
    if (notice_ == Notice::Found) {
        ui::showToastInfo(ui::tr("mod_rtc.found"), NOTICE_MS);
    } else {
        ui::showToastAlert(ui::tr("mod_rtc.lost"), NOTICE_MS);
    }
    notice_ = Notice::None;
}

void RtcModule::describe(char* buf, size_t len) const {
    const int quarters = std::abs(reading_.temperatureQuarters);
    char drift[32] = "";
    if (driftKnown_) {
        snprintf(drift, sizeof(drift), "\n%s: %+lld s", ui::tr("mod_rtc.drift"),
                 static_cast<long long>(drift_));
    }
    char lastSync[20];
    if (reading_.lastLoad != 0) {
        struct tm t;
        localtime_r(&reading_.lastLoad, &t);
        strftime(lastSync, sizeof(lastSync), "%Y-%m-%d %H:%M", &t);
    } else {
        snprintf(lastSync, sizeof(lastSync), "%s", ui::tr("mod_rtc.never"));
    }
    snprintf(buf, len, "DS3231\n%s\n%s: %s%d.%02d C%s\n%s: %s",
             ui::tr(reading_.valid ? "mod_rtc.valid" : "mod_rtc.not_set"),
             ui::tr("mod_rtc.temperature"), reading_.temperatureQuarters < 0 ? "-" : "",
             quarters / QUARTERS_PER_DEGREE, (quarters % QUARTERS_PER_DEGREE) * HUNDREDTHS_PER_QUARTER,
             drift, ui::tr("mod_rtc.last_sync"), lastSync);
}

} // namespace cdc::mod_rtc

extern "C" void mod_rtc_register() {
    cdc::core::ModuleRegistry::instance().registerInitializer([]() {
        cdc::mod_rtc::RtcModule::instance().init();
    });
}
