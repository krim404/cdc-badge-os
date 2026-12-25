#pragma once

#include "cdc_hal/ISleepController.h"
#include <atomic>
#include <cstdint>
#include <mutex>

// Forward declarations
namespace cdc::ui {
class LockScreenView;
}
namespace cdc::hal {
class IPowerManager;
}

namespace cdc::ui {

// Light sleep timeout in milliseconds: idle time on the lock screen before light sleep
static constexpr uint32_t LIGHT_SLEEP_TIMEOUT_MS = 120 * 1000;

// Maximum number of sleep inhibitors
static constexpr uint8_t MAX_SLEEP_INHIBITORS = 8;

/**
 * \brief Decides whether a light-sleep wakeup ends the lock-screen sleep loop.
 * \param source Wakeup source reported by the sleep controller.
 * \param usbPresent VBUS present or a USB host has enumerated the badge.
 * \param keypadActive Keypad IRQ line low or a key held at wakeup.
 * \return `true` to wake fully, `false` to refresh the clock and sleep again.
 */
constexpr bool wakeupEndsSleep(hal::WakeupSource source, bool usbPresent, bool keypadActive) {
    if (usbPresent) return true;
    if (source == hal::WakeupSource::TIMER || source == hal::WakeupSource::GPIO) {
        return keypadActive;
    }
    return true;
}

// Light sleep management for lock screen
class SleepManager {
public:
    static SleepManager& instance();

    // Initialize with dependencies
    void init(hal::ISleepController* sleep, hal::IPowerManager* power, LockScreenView* lockScreen);

    // Check if should enter sleep (call from ui_process when on lock screen)
    void checkLockScreenSleep(uint32_t nowMs);

    // Reset the sleep timer (on key press or activity)
    void resetTimer(uint32_t nowMs);

    // Reset timer to current time
    void resetTimer();

    // Check if currently in light sleep
    bool isInLightSleep() const { return inLightSleep_; }

    // === Sleep Inhibitor API ===
    // Safe from any task. A reason is stored as the caller's pointer: it must
    // stay valid until removeSleepInhibitor returns.

    /**
     * Add a sleep inhibitor (prevents sleep while active)
     * @param reason Identifier for the inhibitor (e.g., module name)
     * @return true if added, false if already exists or full
     */
    bool addSleepInhibitor(const char* reason);

    /**
     * Remove a sleep inhibitor
     * @param reason Identifier to remove
     * @return true if removed, false if not found
     */
    bool removeSleepInhibitor(const char* reason);

    /**
     * Check if sleep is currently inhibited
     */
    bool isSleepInhibited() const { return inhibitorCount_ > 0; }

    /**
     * Get count of active inhibitors
     */
    uint8_t getInhibitorCount() const { return inhibitorCount_; }

#if FEATURE_AGENT_DEBUG
    /**
     * Request one lock-screen sleep at the next checkLockScreenSleep() on the
     * lock screen, regardless of USB presence and the idle timeout; dropped
     * while a sleep inhibitor is active. Its first wakeup, whatever the cause,
     * ends the sleep, and USB re-enumerates afterwards.
     */
    void debugRequestSleep() { debugSleepRequested_ = true; }

    /** \brief The lock screen's deep sleep, as a long press on N enters it. Does not return. */
    void enterDeepSleep();

    /**
     * Drop a pending debugRequestSleep()
     */
    void debugCancelSleep() { debugSleepRequested_ = false; }
#endif

private:
    SleepManager() = default;

    void enterLockScreenSleep();
    bool handleWakeup();
    bool usbPresent() const;
    bool keyLockKeepsSleep() const;
    bool oneShotSleep() const;
    void updateCaffeinatedIcon();

    hal::ISleepController* sleep_ = nullptr;
    hal::IPowerManager* power_ = nullptr;
    LockScreenView* lockScreen_ = nullptr;

    uint32_t lockScreenEnteredMs_ = 0;
    bool inLightSleep_ = false;

    // Last clock string rendered during the light-sleep loop ("HH:MM"); used to
    // skip e-paper writes on wakeups that do not change the displayed minute.
    char lastRenderedHHMM_[6] = {0};

    // Sleep inhibitors, changed under inhibitorMutex_
    std::mutex inhibitorMutex_;
    const char* inhibitors_[MAX_SLEEP_INHIBITORS] = {};
    std::atomic<uint8_t> inhibitorCount_{0};

#if FEATURE_AGENT_DEBUG
    bool debugSleepRequested_ = false;
    // The running lock-screen sleep was requested by debugRequestSleep().
    bool debugSleepActive_ = false;
#endif
};

} // namespace cdc::ui
