/**
 * \file SleepBackstop.h
 * \brief RTC watchdog backstop of the lock-screen light sleep.
 *
 * The backstop is the RTC watchdog with stage 0 set to a system reset, which
 * keeps RTC memory and reports ESP_RST_WDT. The sleep controller arms it
 * before every light sleep, so each wake iteration restarts it, and the sleep
 * loop disarms it when it ends; while the badge is awake outside that loop it
 * is off. A sleep that never wakes or a wake path that hangs therefore ends in
 * a reset instead of a frozen badge. Deep sleep never runs with it armed.
 */

#pragma once

#include <cstdint>

namespace cdc::core {

/** \brief Backstop time beyond the sleep timer, in seconds. */
inline constexpr uint32_t kSleepBackstopMarginS = 40;

/** \brief Timeout and counting mode of the backstop for one light sleep. */
struct SleepBackstopPlan {
    uint32_t seconds;    ///< Timeout without a new arm.
    bool countsInSleep;  ///< Counts during light sleep; otherwise only awake time counts.
};

/**
 * \brief Backstop for one light sleep with the given timer wakeup.
 *
 * With a timer that fits the watchdog range, the backstop counts in sleep and
 * runs out kSleepBackstopMarginS after the timer wakeup. Without a timer (key
 * and charger wakeup only) or with a timer beyond the range, nothing feeds it
 * during the sleep, so it counts awake time only: kSleepBackstopMarginS for the
 * sleep entry and the wake path.
 *
 * \param timerS Armed timer wakeup in seconds, 0 without one.
 * \param maxS Longest watchdog timeout in seconds.
 */
constexpr SleepBackstopPlan sleepBackstopPlan(uint64_t timerS, uint64_t maxS) {
    if (timerS != 0 && maxS >= kSleepBackstopMarginS && timerS <= maxS - kSleepBackstopMarginS) {
        return {static_cast<uint32_t>(timerS + kSleepBackstopMarginS), true};
    }
    return {kSleepBackstopMarginS, false};
}

/**
 * \brief Arms or re-arms the backstop for a light sleep, see sleepBackstopPlan().
 * \param timerS Armed timer wakeup in seconds, 0 without one.
 */
void sleepBackstopArmForTimer(uint64_t timerS);

/**
 * \brief Arms or re-arms the backstop: a system reset after `seconds` without
 *        a new arm.
 * \param seconds Timeout, at least 1; capped at the watchdog range.
 * \param countsInSleep Count during light sleep too, not only awake time.
 */
void sleepBackstopArm(uint32_t seconds, bool countsInSleep);

/** \brief Disarms the backstop. */
void sleepBackstopDisarm();

/** \brief Whether the backstop is armed. */
bool sleepBackstopArmed();

/**
 * \brief Whether the last reset was the backstop running out. The first call
 *        of a boot decides and logs it; later calls return the same result.
 */
bool sleepBackstopBoot();

}  // namespace cdc::core
