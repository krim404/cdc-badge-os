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
 * \ref CHECK_INTERVAL_MS. A read loads the system time from it when the
 * system time is not set, and once per \ref DRIFT_SYNC_INTERVAL_MS when the
 * two differ by at most \ref hal::MAX_DRIFT_CORRECTION_S. A toast reports when the
 * DS3231 appears or goes after start; Tools > RTC shows its state while it is
 * attached. While the module is stopped, the DS3231 is neither read nor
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

private:
    /** \brief Toast waiting for a free screen. */
    enum class Notice : uint8_t { None, Found, Lost };

    RtcModule() : core::ModuleBase("mod_rtc") {}

    void check(uint32_t nowMs);
    void presentNotice();

    hal::ExternalClockReading reading_;
    bool checked_ = false;
    bool found_ = false;
    bool driftKnown_ = false;
    time_t drift_ = 0;           ///< DS3231 time minus system time at the last read, seconds.
    uint32_t lastCheckMs_ = 0;
    uint32_t lastLoadMs_ = 0;    ///< Uptime of the last load or daily check, or of the detection.
    Notice notice_ = Notice::None;
};

} // namespace cdc::mod_rtc

extern "C" void mod_rtc_register();
