/**
 * \file PluginTrigger.h
 * \brief Starts a plugin that is not loaded when something happens on a pin:
 *        a device sends a frame (UartTrigger.h) or the level changes
 *        (GpioTrigger.h).
 *
 * Each trigger has one owner among the installed plugins (uartTriggerOwner(),
 * gpioTriggerOwner()) and listens while nobody holds its pin. An event waits
 * for TRIGGER_LIFETIME_MS: the unlocked badge starts the owner
 * (PluginManager::processMainTask()), the locked badge asks for the unlock
 * (triggerAlertProcess()). Its pin wakes the badge from light sleep.
 *
 * A trigger without an owner uses no buffer, driver or wakeup pin. Safe from
 * any task; the lock of a trigger is never held while waiting for the plugin
 * call lock.
 */

#pragma once

#include "cdc_core/Raii.h"
#include "cdc_core/feature_flags.h"
#include "cdc_hal/ISleepController.h"
#include "plugin_manager/TriggerCore.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

namespace cdc::plugin_manager {

class PluginTrigger {
public:
    /// Every trigger of the badge.
    static const std::array<PluginTrigger*, 2>& all();

    /// Closes the port of a trigger on `pin`. Called after the caller has
    /// entered itself in the pin lock table.
    static void yieldPin(uint8_t pin);
    /// Drops every waiting event.
    static void discardAll();
    /// True while an event waits for the start of its plugin.
    [[nodiscard]] static bool anyPending();
    /// Main task, before a light sleep: sets the pins that wake the badge.
    static void armForSleep(cdc::hal::ISleepController& sleep);
    /// Main task, after each of these sleeps. With `wait` it gives a UART
    /// device time to repeat a frame that was cut by the wakeup, and ends
    /// early when a key is down.
    /// \param pin_wake a pin woke the badge, not the timer.
    /// \return true when an event waits.
    static bool afterSleep(cdc::hal::ISleepController& sleep, bool pin_wake, bool wait);

    /// Plugin tick: opens the port once it is free, looks for events and drops
    /// one that is too old. \param port_free false while the port must stay closed.
    void pump(bool port_free);

    /// True while an event waits and the start of its plugin was not tried.
    [[nodiscard]] bool pending() const { return pending_.load(); }
    /// Id of the plugin to start for that event, or empty.
    [[nodiscard]] std::string pendingStart();
    /// Marks the start as tried. The event stays for the plugin to take.
    void startDone();
    /// True once per event, for the toast that it waits.
    [[nodiscard]] bool takeNotice();
    /// Number of the newest event.
    [[nodiscard]] uint32_t eventNumber() const { return event_number_.load(); }
    /// Drops the waiting event.
    void discard();

    /// Key of the toast text on the unlocked badge.
    [[nodiscard]] virtual const char* waitingKey() const = 0;
    /// Whether the alert of the locked badge names the plugin.
    [[nodiscard]] virtual bool alertNamesPlugin() const = 0;

#if FEATURE_AGENT_DEBUG
    struct DebugState {
        std::string owner;
        int         pin;
        bool        listening;
        bool        resting;  ///< the limit of the locked badge is reached
        bool        waiting;
        uint32_t    events;
        uint32_t    wakes;
    };
    [[nodiscard]] DebugState debugState();
#endif

protected:
    static constexpr int NO_PIN = -1;

    PluginTrigger();
    ~PluginTrigger() = default;
    PluginTrigger(const PluginTrigger&) = delete;
    PluginTrigger& operator=(const PluginTrigger&) = delete;

    [[nodiscard]] cdc::core::MutexGuard guard() const
    {
        return cdc::core::MutexGuard(static_cast<SemaphoreHandle_t>(mutex_));
    }

    // The members below are called with the lock held.

    /// Sets the owner on `pin`, an empty `id` for none: closes the port and
    /// drops the waiting event.
    void setOwner(const std::string& id, uint8_t pin);
    void closePort();
    void dropEvent();
    /// A new event arrived. On the locked badge one that finds no other
    /// waiting counts for the limit; beyond the limit it is dropped.
    void noteEvent(bool was_waiting);

    /// Opens the port on pin_, or frees what it had opened and returns false.
    virtual bool open(uint32_t now_ms) = 0;
    virtual void close() = 0;
    /// Looks at the open port.
    virtual void poll(uint32_t now_ms) = 0;
    [[nodiscard]] virtual bool holdsEvent() const = 0;
    virtual void wipeEvent() = 0;
    virtual void expire(uint32_t now_ms) = 0;

    std::string  owner_;
    uint8_t      pin_       = 0;
    bool         listening_ = false;
    TriggerLimit limit_;
#if FEATURE_AGENT_DEBUG
    uint32_t     debug_wakes_ = 0;
#endif

private:
    void publish();

    void*                 mutex_;  // FreeRTOS SemaphoreHandle_t
    bool                  start_due_   = false;
    bool                  notice_due_  = false;
    uint32_t              retry_at_ms_ = 0;
    std::atomic<bool>     owned_{false};
    std::atomic<bool>     pending_{false};
    std::atomic<int>      listen_pin_{NO_PIN};
    std::atomic<uint32_t> event_number_{0};
};

}  // namespace cdc::plugin_manager
