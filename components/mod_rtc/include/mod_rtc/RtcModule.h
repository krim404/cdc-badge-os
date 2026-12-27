#pragma once

#include "cdc_core/ModuleBase.h"
#include "cdc_hal/IRtc.h"
#include "mod_rtc/RtcSchedule.h"

namespace cdc::mod_rtc {

/**
 * \brief DS3231 real-time clock on the expansion bus (SAO port, I2C1).
 *
 * Reads the DS3231 through IRtc::syncExternalClock once at start, and
 * after that only while the badge is unlocked, at most once per
 * \ref CHECK_INTERVAL_MS, and when Tools > RTC opens. hal::clockSyncAction()
 * decides which clock a read sets; the first read that finds the DS3231 while
 * unlocked and then one per \ref DRIFT_SYNC_INTERVAL_MS correct the drift of the
 * system time. A toast reports when the DS3231 appears or goes after start;
 * Tools > RTC shows its state while it is attached and offers the sync in both
 * directions. While the module is stopped, the DS3231 is neither read nor
 * written.
 */
class RtcModule : public core::ModuleBase {
public:
    static RtcModule& instance();

    const char* getVersion() const override { return "1.0.0"; }

    bool init() override;
    bool start() override;
    void stop() override;
    uint8_t getMenuItems(core::ModuleMenuItem* items, uint8_t maxItems) override;
    void onTick(uint32_t nowMs) override;

    /** \brief Whether the last read found a DS3231. */
    bool isFound() const { return found_; }

    /**
     * \brief Writes the state of the DS3231 as text for Tools > RTC.
     * \param buf Output buffer.
     * \param len Size of \p buf.
     */
    void describe(char* buf, size_t len) const;

    /** \brief Reads the DS3231 and syncs the clocks as \p mode allows; an empty reading while stopped. */
    const hal::ExternalClockReading& sync(hal::ClockSync mode);

private:
    /** \brief Toast waiting for a free screen. */
    enum class Notice : uint8_t { None, Found, Lost };

    RtcModule() : core::ModuleBase("mod_rtc") {}

    void check(uint32_t nowMs);
    void presentNotice();

    hal::ExternalClockReading reading_;
    bool checked_ = false;
    bool found_ = false;
    bool synced_ = false;        ///< A sync or drift check happened since boot.
    uint32_t lastCheckMs_ = 0;
    uint32_t lastSyncMs_ = 0;    ///< Uptime of the last sync or drift check by \ref check.
    Notice notice_ = Notice::None;
};

} // namespace cdc::mod_rtc

extern "C" void mod_rtc_register();
