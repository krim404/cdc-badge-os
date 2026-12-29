#include "cdc_os_ui/SleepManager.h"
#include "cdc_os_ui/AlarmService.h"
#include "cdc_os_ui/views/LockScreenView.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_hal/ISleepController.h"
#include "cdc_hal/IPowerManager.h"
#include "cdc_hal/IDisplay.h"
#include "cdc_hal/IKeypad.h"
#include "cdc_core/EventBus.h"
#include "cdc_core/SleepBackstop.h"
#include "cdc_core/SleepTrace.h"
#include "cdc_msg/MessageTransfer.h"
#include "plugin_manager/PluginTrigger.h"
#include "usb_badge/usb_cdc.h"
#include "cdc_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <ctime>
#include <cstdio>
#include <cstring>

static const char* TAG = "SleepMgr";

// Time after a key wakeup for the chord that releases the key lock to begin
static constexpr uint32_t KEY_UNLOCK_GRACE_MS = 500;
static constexpr uint32_t KEY_UNLOCK_POLL_MS = 50;

namespace cdc::ui {

/**
 * \brief Forward declaration for lock-screen power status icon refresh.
 */
void updatePowerStatusIcons();

/**
 * \brief Forward declaration for closing the modals over the lock screen.
 */
void closeModalsForSleep();

/**
 * \brief Forward declaration for the battery policy sample and action.
 */
void serviceBatteryPolicy(uint32_t nowMs);

/**
 * \brief Returns singleton sleep manager instance.
 * \return Reference to global `SleepManager` instance.
 */
SleepManager& SleepManager::instance() {
    static SleepManager s_instance;
    return s_instance;
}

/**
 * \brief Initializes sleep-manager dependencies and state.
 * \param sleep Sleep controller dependency.
 * \param power Power manager dependency.
 * \param lockScreen Lock-screen view dependency.
 * \return void
 */
void SleepManager::init(hal::ISleepController* sleep, hal::IPowerManager* power, LockScreenView* lockScreen) {
    sleep_ = sleep;
    power_ = power;
    lockScreen_ = lockScreen;
    lockScreenEnteredMs_ = 0;
    inLightSleep_ = false;
}

/**
 * \brief Resets lock-screen sleep timer using explicit timestamp.
 * \param nowMs Current monotonic time in milliseconds.
 * \return void
 */
void SleepManager::resetTimer(uint32_t nowMs) {
    lockScreenEnteredMs_ = nowMs;
}

/**
 * \brief Resets lock-screen sleep timer using current system tick.
 * \return void
 */
void SleepManager::resetTimer() {
    lockScreenEnteredMs_ = esp_timer_get_time() / 1000;
}

/**
 * \brief Evaluates whether lock-screen light sleep should be entered.
 * \param nowMs Current monotonic time in milliseconds.
 * \return void
 */
void SleepManager::checkLockScreenSleep(uint32_t nowMs) {
    // Only on lock screen (depth == 1); reaching it has locked the badge
    if (ViewStack::instance().depth() != 1) return;
    if (!lockScreen_) return;

#if FEATURE_AGENT_DEBUG
    if (debugSleepRequested_) {
        debugSleepRequested_ = false;
        if (!isSleepInhibited()) {
            debugSleepActive_ = true;
            enterLockScreenSleep();
            debugSleepActive_ = false;
        }
        return;
    }
#endif

    // Initialize timer if needed
    if (lockScreenEnteredMs_ == 0) {
        lockScreenEnteredMs_ = nowMs;
        return;
    }

    // Skip while USB powers the badge or a host has enumerated it
    if (usbPresent()) {
        lockScreenEnteredMs_ = nowMs;  // Reset timer
        // Remove light sleep icon if shown
        if ((lockScreen_->getStatusIcons() & StatusIcon::LIGHT_SLEEP) != StatusIcon::NONE) {
            lockScreen_->removeStatusIcon(StatusIcon::LIGHT_SLEEP);
        }
        return;
    }

    // Skip if sleep is inhibited (caffeinated mode), an alarm rings or a
    // badge-to-badge transfer runs
    if (isSleepInhibited() || AlarmService::instance().isRinging() ||
        msg::MessageTransfer::instance().transferRuns()) {
        lockScreenEnteredMs_ = nowMs;  // Reset timer
        return;
    }

    // Check timeout. Signed: lockScreenEnteredMs_ may be stamped later than nowMs.
    const int32_t elapsed = static_cast<int32_t>(nowMs - lockScreenEnteredMs_);
    // An event of a plugin trigger waits for the unlock at most its lifetime.
    if (elapsed >= static_cast<int32_t>(LIGHT_SLEEP_TIMEOUT_MS) &&
        !plugin_manager::PluginTrigger::anyPending()) {
        enterLockScreenSleep();
    }
}

#if FEATURE_AGENT_DEBUG
void SleepManager::enterDeepSleep() {
    lockScreen_->enterDeepSleep();
}
#endif

/**
 * \brief Enters lock-screen light sleep flow and handles wakeup.
 * \return void
 */
void SleepManager::enterLockScreenSleep() {
    if (!lockScreen_ || !sleep_) return;

    auto& bus = cdc::core::EventBus::instance();
    bus.publish(cdc::core::EventType::SYSTEM_SLEEP_INCOMING);
    bus.process();
    closeModalsForSleep();
    // The UI pass that arms the key lock does not run during the sleep loop.
    auto* keypad = hal::getKeypadInstance();
    if (keypad) keypad->setKeyLockArmed(!ViewStack::instance().hasModal());
    lockScreen_->finishLockAnimation();
    CDC_SLEEP_STAGE(LoopEnter, oneShotSleep() ? 1u : 0u);

    lockScreen_->addStatusIcon(StatusIcon::LIGHT_SLEEP);
    inLightSleep_ = true;

    // Render the icon synchronously so the full SPI command/data stream reaches
    // the panel before light sleep halts the chip; otherwise an in-flight
    // refresh is frozen mid-transfer and the panel is left half-rendered.
    ViewStack::instance().render(true);
    CDC_SLEEP_STAGE(IconRendered, 0);
    bus.publish(cdc::core::EventType::SYSTEM_SLEEP);
    bus.process();

    // Light-sleep loop: timer wakeups refresh the clock and re-enter sleep at
    // constant stack depth; a key/USB/unknown wakeup, a due alarm or any wakeup
    // of a one-shot sleep exits the loop. Every enterLightSleep() arms the
    // sleep backstop; it is disarmed once the loop and the USB step are done.
    do {
        plugin_manager::PluginTrigger::armForSleep(*sleep_);
        sleep_->enterLightSleep();
    } while (handleWakeup());
    CDC_SLEEP_STAGE(LoopExit, 0);
    bus.publish(cdc::core::EventType::SYSTEM_WAKE);

    // The regular sleep runs only while USB is absent; if USB is present after
    // the loop it was plugged in during sleep, so force a re-enumeration to make
    // the host attach without a manual re-plug. Covers every exit path,
    // including a key-press wakeup that happens to discover USB. A one-shot
    // sleep started with USB attached and re-enumerates whatever the charger
    // reports.
    const bool reenumerate = oneShotSleep() || (power_ && power_->isUsbConnected());
    if (reenumerate) {
        usb_cdc_reenumerate();
    }
    CDC_SLEEP_STAGE(Reenumerated, (reenumerate ? 1u : 0u) |
                                      (hal::getBluetoothControllerInstance() &&
                                       hal::getBluetoothControllerInstance()->isConnected() ? 2u : 0u));
    cdc::core::sleepBackstopDisarm();
}

/**
 * \brief Handles wakeup behavior after light sleep.
 * \return `true` if light sleep should be re-entered (timer or charger
 *         wakeup without USB, a key or a due alarm, in a sleep that is not
 *         one-shot), `false` to exit the lock-screen sleep loop, also when
 *         the background beacon search finds a new badge or a peer connects
 *         in its window, or an event for a plugin trigger arrives.
 */
bool SleepManager::handleWakeup() {
    if (!sleep_ || !lockScreen_) return false;

    // Immediately ensure backlight is off after wakeup to prevent glitches
    // (LEDC may briefly show wrong state after light sleep)
    auto* display = hal::getDisplayInstance();
    if (display && !display->isBacklightOn()) {
        display->backlightOff();
    }

    // CRITICAL and EMPTY do not return here.
    serviceBatteryPolicy(static_cast<uint32_t>(esp_timer_get_time() / 1000));

    // The charger wakeup callback refreshed the cached status during recovery,
    // so USB presence is current here even though the main loop did not run.
    // A due alarm ends the sleep so that the main loop rings it.
    // A wakeup that keeps the sleep runs the background beacon search window
    // of the current search slot; a badge found for the first time ends the
    // sleep so that the main loop shows its alert, and a peer that connected
    // in the window ends it so that the main loop runs its transfer.
    // An event for a plugin trigger ends the sleep; it waits for the unlock.
    // A key press on an engaged key lock does not end the sleep.
    // Trace detail: bit 0 one-shot, bit 1 USB present, bit 2 keypad, bit 3
    // alarm due, bit 4 ends the loop, bit 5 new beacon badge or a peer
    // connected in the window, bits 8 to 15 wakeup source.
    const hal::WakeupSource source = sleep_->getWakeupSource();
    const bool usb = usbPresent();
    const bool keypad = sleep_->wasKeypadWakeup() && (usb || !keyLockKeepsSleep());
    const bool alarmDue = AlarmService::instance().isDue();
    bool ends = oneShotSleep() || wakeupEndsSleep(source, usb, keypad) || alarmDue;
    const bool triggerWait = (!ends || oneShotSleep()) && !sleep_->wasKeypadWakeup();
    ends = plugin_manager::PluginTrigger::afterSleep(*sleep_, source == hal::WakeupSource::GPIO, triggerWait) || ends;
    if (!ends && triggerWait) {
        auto* keys = hal::getKeypadInstance();
        ends = keys && keys->anyKeyDown() && !keyLockKeepsSleep();
    }
    const bool beaconFound = !ends && msg::MessageTransfer::instance().runSleepSearchWindow();
    ends = ends || beaconFound;
    CDC_SLEEP_STAGE(Decided, (oneShotSleep() ? 1u : 0u) | (usb ? 2u : 0u) | (keypad ? 4u : 0u) |
                                 (alarmDue ? 8u : 0u) | (ends ? 16u : 0u) |
                                 (beaconFound ? 32u : 0u) |
                                 (static_cast<uint32_t>(source) << 8));
    if (ends) {
        lockScreen_->removeStatusIcon(StatusIcon::LIGHT_SLEEP);
        lockScreenEnteredMs_ = esp_timer_get_time() / 1000;  // Reset timer
        inLightSleep_ = false;
        updatePowerStatusIcons();
        lockScreen_->markDirty();
        return false;
    }

    // Refresh-only wakeup: update the clock, keep the sleep icon, re-enter sleep.
    char hhmm[6] = {0};
    time_t now = time(nullptr);
    struct tm* tm = localtime(&now);
    if (tm) {
        char buf[40];
        snprintf(hhmm, sizeof(hhmm), "%02d:%02d", tm->tm_hour, tm->tm_min);
        lockScreen_->setClock(hhmm);
        snprintf(buf, sizeof(buf), "%02d.%02d.%04d", tm->tm_mday, tm->tm_mon + 1, tm->tm_year + 1900);
        lockScreen_->setDate(buf);
    }

    updatePowerStatusIcons();

    // Repaint only when the displayed minute changed, so the extra charger
    // wakeups add no e-paper writes. The lock screen declares
    // prefersLightRefresh(), so this stays a pure partial refresh.
    if (strcmp(hhmm, lastRenderedHHMM_) != 0) {
        strncpy(lastRenderedHHMM_, hhmm, sizeof(lastRenderedHHMM_) - 1);
        lastRenderedHHMM_[sizeof(lastRenderedHHMM_) - 1] = '\0';
        ViewStack::instance().render(true);
    }
    CDC_SLEEP_STAGE(Refreshed, 0);
    return true;
}

/**
 * \brief Decides after a key wakeup whether the key lock keeps the badge
 *        asleep. Blocks while the chord that releases the key lock is held, at
 *        most for the grace time plus its hold time.
 * \return `true` if the key lock is still engaged, `false` without a key lock
 *         or once the chord released it.
 */
bool SleepManager::keyLockKeepsSleep() const {
    auto* keypad = hal::getKeypadInstance();
    if (!keypad) return false;
    const int64_t graceEndUs = esp_timer_get_time() + KEY_UNLOCK_GRACE_MS * 1000LL;
    while (keypad->isKeyLocked()) {
        if (!keypad->isKeyUnlockHeld() && esp_timer_get_time() >= graceEndUs) return true;
        vTaskDelay(pdMS_TO_TICKS(KEY_UNLOCK_POLL_MS));
    }
    return false;
}

/**
 * \brief Returns whether USB powers the badge or a USB host has enumerated it.
 * \return `true` when VBUS is reported by the charger or a host is attached.
 */
bool SleepManager::usbPresent() const {
    return (power_ && power_->isUsbConnected()) || usb_host_enumerated();
}

/**
 * \brief Returns whether the running sleep ends at its first wakeup.
 * \return `true` for a sleep requested by debugRequestSleep().
 */
bool SleepManager::oneShotSleep() const {
#if FEATURE_AGENT_DEBUG
    return debugSleepActive_;
#else
    return false;
#endif
}

/**
 * \brief Sleep inhibitor API implementation.
 */

/**
 * \brief Adds a sleep inhibitor reason.
 * \param reason Inhibitor identifier string.
 * \return `true` if added, otherwise `false`.
 */
bool SleepManager::addSleepInhibitor(const char* reason) {
    if (!reason) return false;
    std::lock_guard<std::mutex> lock(inhibitorMutex_);

    // Check if already exists
    for (uint8_t i = 0; i < inhibitorCount_; i++) {
        if (inhibitors_[i] && strcmp(inhibitors_[i], reason) == 0) {
            return false;  // Already exists
        }
    }

    // Check if full
    if (inhibitorCount_ >= MAX_SLEEP_INHIBITORS) {
        LOG_W(TAG, "Sleep inhibitor list full, cannot add: %s", reason);
        return false;
    }

    // Add inhibitor
    inhibitors_[inhibitorCount_++] = reason;
    LOG_I(TAG, "Sleep inhibitor added: %s (count=%d)", reason, static_cast<int>(inhibitorCount_.load()));

    // Update icon
    updateCaffeinatedIcon();
    return true;
}

/**
 * \brief Removes a sleep inhibitor reason.
 * \param reason Inhibitor identifier string.
 * \return `true` if removed, otherwise `false`.
 */
bool SleepManager::removeSleepInhibitor(const char* reason) {
    if (!reason) return false;
    std::lock_guard<std::mutex> lock(inhibitorMutex_);

    // Find and remove
    for (uint8_t i = 0; i < inhibitorCount_; i++) {
        if (inhibitors_[i] && strcmp(inhibitors_[i], reason) == 0) {
            // Shift remaining entries
            for (uint8_t j = i; j < inhibitorCount_ - 1; j++) {
                inhibitors_[j] = inhibitors_[j + 1];
            }
            inhibitors_[--inhibitorCount_] = nullptr;

            LOG_I(TAG, "Sleep inhibitor removed: %s (count=%d)", reason, static_cast<int>(inhibitorCount_.load()));

            // Update icon
            updateCaffeinatedIcon();
            return true;
        }
    }

    return false;  // Not found
}

/**
 * \brief Updates caffeinated icon visibility on lock screen.
 * \return void
 */
void SleepManager::updateCaffeinatedIcon() {
    if (!lockScreen_) return;

    if (inhibitorCount_ > 0) {
        lockScreen_->addStatusIcon(StatusIcon::CAFFEINATED);
    } else {
        lockScreen_->removeStatusIcon(StatusIcon::CAFFEINATED);
    }
}

} // namespace cdc::ui
