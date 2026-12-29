/**
 * \file PluginCallLimit.h
 * \brief Time limits of a plugin call and the clock that measures it.
 *
 * Header-only and free of ESP-IDF dependencies. PluginCallGuard applies the
 * limits.
 */
#pragma once

#include <cstdint>

namespace cdc::plugin_manager {

/// Busy time of a call that keeps the main task from serving keys, menus and
/// the lock. Encoding a large QR code takes up to 3 s.
inline constexpr uint32_t kPluginMainBusyMaxMs = 8000;

/// Busy time of plugin_on_enter, which runs below the loading toast, and of
/// calls on the plugin tick task, which leave the main task running. Holds a
/// batch of Olm keys, more than 100 million WASM instructions.
inline constexpr uint32_t kPluginLongBusyMaxMs = 60000;

/// Whole time of a call on the main task, waits included; below the timeout of
/// the main watchdog and above the longest wait of one host function (60 s).
inline constexpr uint32_t kPluginMainTotalMaxMs = 75000;

/// Limits of one outermost plugin call.
struct PluginCallLimits {
    uint32_t busyMs;   ///< Interpreter and host functions, without waits.
    uint32_t totalMs;  ///< Waits included; 0 for no limit.
};

/**
 * \brief Limits of a call.
 * \param onMainTask The call runs on the main task, not on the tick task.
 * \param entering   The export is plugin_on_enter.
 */
constexpr PluginCallLimits pluginCallLimits(bool onMainTask, bool entering)
{
    return {onMainTask && !entering ? kPluginMainBusyMaxMs : kPluginLongBusyMaxMs,
            onMainTask ? kPluginMainTotalMaxMs : 0};
}

/**
 * \brief Clock of the outermost running plugin call, without time source and
 *        locking (both are the caller's). Times in ms may wrap.
 *
 * A wait is the time inside a host function that is bounded by a network
 * timeout. It counts for the total time only.
 */
class PluginCallClock {
public:
    /// Starts a call at `nowMs`.
    void begin(PluginCallLimits limits, uint32_t nowMs)
    {
        limits_ = limits;
        startMs_ = nowMs;
        waitedMs_ = 0;
        waiting_ = false;
    }

    /// Starts a wait; waits do not nest.
    void beginWait(uint32_t nowMs)
    {
        waiting_ = true;
        waitStartMs_ = nowMs;
    }

    /// Ends the wait.
    void endWait(uint32_t nowMs)
    {
        waitedMs_ += currentWaitMs(nowMs);
        waiting_ = false;
    }

    /// Whether the call has used up one of its limits at `nowMs`.
    bool expired(uint32_t nowMs) const
    {
        const uint32_t totalMs = nowMs - startMs_;
        if (limits_.totalMs != 0 && totalMs >= limits_.totalMs) return true;
        return totalMs - waitedMs_ - currentWaitMs(nowMs) >= limits_.busyMs;
    }

private:
    uint32_t currentWaitMs(uint32_t nowMs) const { return waiting_ ? nowMs - waitStartMs_ : 0; }

    PluginCallLimits limits_{};
    uint32_t startMs_ = 0;
    uint32_t waitStartMs_ = 0;
    uint32_t waitedMs_ = 0;
    bool waiting_ = false;
};

}  // namespace cdc::plugin_manager
