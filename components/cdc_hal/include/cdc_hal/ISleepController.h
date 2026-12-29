#pragma once

#include "cdc_core/IService.h"
#include <cstddef>
#include <cstdint>
#include <ctime>

namespace cdc::hal {

/**
 * Sleep mode types
 */
enum class SleepMode : uint8_t {
    NONE,           // Not sleeping
    LIGHT_SLEEP,    // CPU paused, RAM kept, most pins high-impedance
    DEEP_SLEEP      // Full power down, causes reset on wake
};

/**
 * Wakeup source
 */
enum class WakeupSource : uint8_t {
    UNKNOWN,
    TIMER,          // Timer wakeup
    GPIO,           // GPIO wakeup (keypad)
    TOUCHPAD,       // Touch wakeup
    EXT0,           // EXT0 wakeup
    EXT1            // EXT1 wakeup
};

/**
 * Callback types for sleep/wakeup events
 */
using SleepCallback = void (*)(void* context);

/**
 * Sleep callback registration entry
 */
struct SleepCallbackEntry {
    const char* moduleName;     // For debugging/unregister
    SleepCallback callback;
    void* context;
    uint8_t priority;           // Lower = called first (0-255)
};

/** \brief A pin besides the badge's own ones that wakes it from light sleep. */
struct ExtraWakePin {
    int  gpio = -1;     ///< -1 for none
    bool high = false;  ///< level that wakes the badge
};
constexpr size_t EXTRA_WAKE_PINS = 2;

/** \brief Seconds per minute, the resolution of the lock-screen clock. */
constexpr uint32_t CLOCK_MINUTE_S = 60;

/** \brief Delay after a minute boundary at which a minute-aligned timer ends. */
constexpr uint64_t CLOCK_ALIGN_MARGIN_US = 100000;

/**
 * \brief Light-sleep timer for an interval, aligned to the wall-clock minute.
 *
 * An interval of at least one minute ends CLOCK_ALIGN_MARGIN_US after the
 * last minute boundary within the interval, so the lock-screen clock changes
 * with the minute and every timer wakeup shows a new minute. A shorter
 * interval runs unaligned. Any clock works, an unset one included.
 *
 * \param intervalS Light-sleep interval in seconds, 0 for no timer.
 * \param nowUs Wall-clock time in microseconds since the epoch.
 * \return Timer in microseconds, 0 for no timer.
 */
constexpr uint64_t lightSleepTimerUs(uint32_t intervalS, int64_t nowUs) {
    constexpr int64_t minuteUs = static_cast<int64_t>(CLOCK_MINUTE_S) * 1000000;
    const uint64_t intervalUs = static_cast<uint64_t>(intervalS) * 1000000;
    if (intervalS < CLOCK_MINUTE_S) return intervalUs;
    const uint64_t intoMinuteUs = static_cast<uint64_t>(((nowUs % minuteUs) + minuteUs) % minuteUs);
    return intervalUs - intoMinuteUs + CLOCK_ALIGN_MARGIN_US;
}

/**
 * \brief Light-sleep timer that ends CLOCK_ALIGN_MARGIN_US after the next
 *        wall-clock multiple of a period, so every badge with a set clock
 *        wakes at the same moments.
 *
 * \param periodS Period in seconds, 0 for no timer.
 * \param nowUs Wall-clock time in microseconds since the epoch.
 * \return Timer in microseconds, 0 for no timer.
 */
constexpr uint64_t periodicWakeupTimerUs(uint32_t periodS, int64_t nowUs) {
    if (periodS == 0) return 0;
    const int64_t periodUs = static_cast<int64_t>(periodS) * 1000000;
    const int64_t intoPeriodUs = ((nowUs % periodUs) + periodUs) % periodUs;
    return static_cast<uint64_t>(periodUs - intoPeriodUs) + CLOCK_ALIGN_MARGIN_US;
}

/**
 * Sleep Controller Interface
 *
 * Manages light sleep and deep sleep modes for the ESP32-S3.
 *
 * Light Sleep: CPU paused, RTC running, RAM kept, GPIO and timer wakeup
 * Deep Sleep: Full power down, causes reset on wake, survives in RTC memory
 */
class ISleepController : public core::IService {
public:
    virtual ~ISleepController() = default;

    /**
     * Enter light sleep mode
     *
     * CPU is paused, but RTC continues. Wakes on:
     * - Timer (configurable interval as lightSleepTimerUs() aligns it, or the
     *   wakeup time or the periodic wakeup if one comes first)
     * - GPIO (keypad or charger interrupt line low, or an extra wake pin at its level)
     *
     * Both wake sources are armed on every call. Returns immediately after
     * wakeup. The secure element is put to sleep on every call, after the
     * pre-sleep callbacks; its next operation wakes it.
     *
     * Every call arms the sleep backstop (cdc_core/SleepBackstop.h) for the
     * armed timer; the caller disarms it with core::sleepBackstopDisarm()
     * when it stops sleeping.
     */
    virtual void enterLightSleep() = 0;

    /**
     * Enter deep sleep mode
     *
     * Full power down. Causes RESET on wakeup.
     * Wakes on GPIO (keypad) and, if alarmWakeup is true and a wakeup time is
     * set, on a timer at that time. Puts the secure element to sleep and disarms the sleep backstop.
     *
     * Before calling:
     * - Turn off backlight
     * - Update display (show sleep icon)
     * - Wait for display refresh to complete
     *
     * This function does NOT return.
     * @param alarmWakeup Arm the timer wakeup for the next alarm
     */
    [[noreturn]] virtual void enterDeepSleep(bool alarmWakeup) = 0;

    /**
     * Get last wakeup source
     */
    virtual WakeupSource getWakeupSource() const = 0;

    /**
     * Whether the keypad was active at the last light-sleep wakeup.
     *
     * True when the I/O expander's IRQ line was low or a key was held at
     * wakeup, whatever the wakeup source. The expander holds its IRQ line low
     * after a key event until the inputs are read, so this distinguishes a key
     * press from a charger-only interrupt (e.g. USB plug or charge status
     * change) and also catches a key event on a timer wakeup.
     */
    virtual bool wasKeypadWakeup() const = 0;

    /**
     * Check if device just woke from deep sleep
     * (persistent flag in RTC memory)
     */
    virtual bool wasInDeepSleep() const = 0;

    /**
     * Clear deep sleep flag (call after handling deep sleep wake)
     */
    virtual void clearDeepSleepFlag() = 0;

    /** Shortest and longest light sleep timer interval in seconds; 0 means no timer wakeup. */
    static constexpr uint32_t LIGHT_SLEEP_INTERVAL_MIN_S = 10;
    static constexpr uint32_t LIGHT_SLEEP_INTERVAL_MAX_S = 86400;

    /**
     * Set and store the light sleep timer interval in seconds
     * @param seconds Interval between timer wakeups: 0 (no timer wakeup) or
     *        LIGHT_SLEEP_INTERVAL_MIN_S to LIGHT_SLEEP_INTERVAL_MAX_S
     * @return false for a value outside that range or when it cannot be
     *         stored; the interval stays unchanged
     */
    virtual bool setLightSleepInterval(uint32_t seconds) = 0;

    /**
     * Get light sleep timer interval
     */
    virtual uint32_t getLightSleepInterval() const = 0;

    /**
     * Set the time the next light or deep sleep wakes at the latest; a time
     * already past wakes after one second. Not persisted.
     * @param unixTime Unix time in seconds (0 = none)
     */
    virtual void setWakeupTime(time_t unixTime) = 0;

    /**
     * Set the period of an additional light-sleep timer wakeup, aligned to
     * the wall clock by periodicWakeupTimerUs(); the earliest of it, the
     * interval timer and the wakeup time ends the sleep. Not persisted.
     * @param seconds Period in seconds, 0 for none
     */
    virtual void setPeriodicWakeup(uint32_t seconds) = 0;

    /**
     * Set further pins whose level wakes the badge from light sleep. A pin
     * that has its wake level at the entry is not armed for that sleep. Not
     * persisted.
     */
    virtual void setExtraWakePins(const ExtraWakePin (&pins)[EXTRA_WAKE_PINS]) = 0;

    /**
     * Whether an armed extra wake pin had its wake level right after the last
     * light sleep
     * @param gpio Pin number
     */
    virtual bool extraPinWoke(int gpio) const = 0;

    /**
     * Prepare GPIO for sleep (disable interrupts to avoid conflicts)
     */
    virtual void prepareGpioForSleep() = 0;

    /**
     * Stabilize GPIO after wakeup (restore edge trigger)
     */
    virtual void stabilizeGpioAfterWakeup() = 0;

    // === Callback Registration ===

    /**
     * Register a callback to be called BEFORE entering sleep
     * Use to prepare module state (stop timers, save data, etc.)
     * @param entry Callback entry with module name and priority
     * @return true if registered successfully
     */
    virtual bool registerPreSleepCallback(const SleepCallbackEntry& entry) = 0;

    /**
     * Register a callback to be called AFTER waking from light sleep
     * Use to resume module operations, refresh data, etc.
     * NOTE: Not called after deep sleep (that's a reset)
     * @param entry Callback entry with module name and priority
     * @return true if registered successfully
     */
    virtual bool registerWakeupCallback(const SleepCallbackEntry& entry) = 0;

    /**
     * Unregister all callbacks for a module
     * @param moduleName Module name used in registration
     */
    virtual void unregisterCallbacks(const char* moduleName) = 0;

#if FEATURE_AGENT_DEBUG
    /**
     * Whether init() had to request RC_FAST in sleep itself because the RTC
     * slow clock already ran from RC_FAST_D256 at boot
     */
    virtual bool debugRcFastKeptByInit() const = 0;
#endif
};

// Factory function
ISleepController* getSleepControllerInstance();

} // namespace cdc::hal
