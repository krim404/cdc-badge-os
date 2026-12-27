#include "mod_rtc/RtcModule.h"
#include "cdc_core/ModuleRegistry.h"
#include "cdc_os_ui/FeedbackPresenter.h"
#include "cdc_ui/I18n.h"
#include "cdc_views/ContextMenuView.h"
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
    {"mod_rtc.none",        "No RTC found"},
    {"mod_rtc.load",        "Take time from RTC"},
    {"mod_rtc.store",       "Write time to RTC"},
    {"mod_rtc.loaded",      "Badge clock set from RTC"},
    {"mod_rtc.stored",      "RTC set from badge clock"},
    {"mod_rtc.invalid",     "RTC time is not valid"},
    {"mod_rtc.clock_unset", "Badge clock is not set"},
    {"mod_rtc.store_failed", "Writing to the RTC failed"},
};

/** \brief Display time of the toasts. */
static constexpr uint16_t NOTICE_MS = 2500;
static constexpr uint8_t MENU_PRIORITY = 121;
static constexpr int QUARTERS_PER_DEGREE = 4;
static constexpr int HUNDREDTHS_PER_QUARTER = 25;

static ui::InfoView s_infoView;
static char s_infoText[256];

static void onInfoMenu(void*);

/** \brief Fills the info view from the last read. */
static void updateInfoView() {
    RtcModule::instance().describe(s_infoText, sizeof(s_infoText));
    s_infoView.init(ui::tr("mod_rtc.title"), s_infoText);
    s_infoView.setHint(ui::tr("core.hint_list_menu"));
    s_infoView.setOnMenu(onInfoMenu);
}

static ui::IView* getInfoView() {
    RtcModule::instance().sync(hal::ClockSync::Check);
    updateInfoView();
    return &s_infoView;
}

/** \brief Sets the badge clock from the DS3231 and reports the result. */
static void onLoad() {
    const hal::ExternalClockReading& r = RtcModule::instance().sync(hal::ClockSync::Load);
    updateInfoView();
    if (r.loaded) {
        ui::showToastSuccess(ui::tr("mod_rtc.loaded"), NOTICE_MS);
    } else {
        ui::showToastError(ui::tr(!r.found ? "mod_rtc.none" : !r.valid ? "mod_rtc.invalid" : "core.failed"),
                           NOTICE_MS);
    }
}

/** \brief Sets the DS3231 from the badge clock and reports the result. */
static void onStore() {
    const hal::ExternalClockReading& r = RtcModule::instance().sync(hal::ClockSync::Store);
    updateInfoView();
    if (r.stored) {
        ui::showToastSuccess(ui::tr("mod_rtc.stored"), NOTICE_MS);
    } else {
        const bool clockSet = hal::getRtcInstance()->isTimeSet();
        ui::showToastError(ui::tr(!r.found ? "mod_rtc.none"
                                           : !clockSet ? "mod_rtc.clock_unset" : "mod_rtc.store_failed"),
                           NOTICE_MS);
    }
}

static void onInfoMenu(void*) {
    const ui::ContextMenuItem items[] = {
        {ui::tr("mod_rtc.load"), onLoad},
        {ui::tr("mod_rtc.store"), onStore},
    };
    ui::showContextMenu(ui::tr("mod_rtc.title"), items, std::size(items));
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

/** \brief Reads the DS3231 once, which loads an unset system time from it. */
bool RtcModule::start() {
    if (!core::ModuleBase::start()) return false;
    found_ = sync(hal::ClockSync::Check).found;
    return true;
}

const hal::ExternalClockReading& RtcModule::sync(hal::ClockSync mode) {
    hal::IRtc* rtc = hal::getRtcInstance();
    reading_ = (rtc && state_ == core::ServiceState::STARTED) ? rtc->syncExternalClock(mode)
                                                              : hal::ExternalClockReading{};
    return reading_;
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

/** \brief Reads the DS3231, with the drift correction when it is due. */
void RtcModule::check(uint32_t nowMs) {
    checked_ = true;
    lastCheckMs_ = nowMs;

    const bool driftDue = driftSyncDue(synced_, nowMs, lastSyncMs_);
    sync(driftDue ? hal::ClockSync::Correct : hal::ClockSync::Check);

    const bool clockWritten = reading_.loaded || reading_.stored;
    if (clockWritten || (driftDue && reading_.valid)) {
        synced_ = true;
        lastSyncMs_ = nowMs;
        if (!clockWritten) {
            LOG_W(TAG, "DS3231 differs by %lld s, not loaded", static_cast<long long>(reading_.drift));
        }
    }

    if (reading_.found != found_) {
        found_ = reading_.found;
        notice_ = found_ ? Notice::Found : Notice::Lost;
        LOG_I(TAG, "DS3231 %s", found_ ? "found" : "lost");
    }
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
    if (!reading_.found) {
        snprintf(buf, len, "%s", ui::tr("mod_rtc.none"));
        return;
    }
    const int quarters = std::abs(reading_.temperatureQuarters);
    char drift[32] = "";
    if (reading_.valid) {
        snprintf(drift, sizeof(drift), "\n%s: %+lld s", ui::tr("mod_rtc.drift"),
                 static_cast<long long>(reading_.drift));
    }
    char lastSync[20];
    if (reading_.lastSync != 0) {
        struct tm t;
        localtime_r(&reading_.lastSync, &t);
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
