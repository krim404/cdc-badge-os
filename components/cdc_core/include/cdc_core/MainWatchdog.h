/**
 * \file MainWatchdog.h
 * \brief Watchdog of the main task: restarts the badge when the main loop
 *        stops passing for kMainWatchdogTimeoutMs.
 *
 * It starts before the plugin system, whose autoload runs plugin code on the
 * main task. The autoload feeds it before every plugin and the main loop on
 * every pass. A periodic check on the esp_timer task
 * aborts with a core dump and restart once the main loop has not passed for
 * the timeout while nothing pauses it, and leaves a marker in RTC memory so
 * the next boot logs the reason (mainWatchdogBoot()).
 *
 * The task watchdog (TWDT, CONFIG_ESP_TASK_WDT_TIMEOUT_S, panic) supervises the
 * check itself: every check feeds a TWDT user, so a blocked esp_timer task ends
 * in a panic too. The main task is no TWDT user of its own: the TWDT has one
 * timeout for every watched task, far below kMainWatchdogTimeoutMs.
 *
 * A pause covers a wait that is long by design and bounded elsewhere: backup
 * export and import, the CCID worker finishing an APDU, light sleep. Pauses
 * nest and may come from any task; the last resume counts as a feed.
 */

#pragma once

#include <cstdint>

namespace cdc::core {

/** \brief Time without a main loop pass, outside pauses, that restarts the badge. */
inline constexpr uint32_t kMainWatchdogTimeoutMs = 90000;

/**
 * \brief Feed and pause bookkeeping of the main watchdog, without clock and
 *        locking (both are the caller's).
 */
class MainWatchdogState {
public:
    /** \brief A main loop pass at `nowMs`. */
    void feed(uint32_t nowMs) { lastFeedMs_ = nowMs; }

    /** \brief Starts a pause; pauses nest. */
    void pause() { ++pauses_; }

    /** \brief Ends a pause; the last one counts as a feed at `nowMs`. */
    void resume(uint32_t nowMs) {
        if (pauses_ == 0) return;
        if (--pauses_ == 0) lastFeedMs_ = nowMs;
    }

    /** \brief Whether a pause runs. */
    bool paused() const { return pauses_ != 0; }

    /** \brief Time since the last feed or resume, in ms (wraps with the clock). */
    uint32_t sinceFeedMs(uint32_t nowMs) const { return nowMs - lastFeedMs_; }

    /** \brief Whether the timeout has run out at `nowMs`. */
    bool expired(uint32_t nowMs) const {
        return !paused() && sinceFeedMs(nowMs) >= kMainWatchdogTimeoutMs;
    }

private:
    uint32_t lastFeedMs_ = 0;
    uint32_t pauses_ = 0;
};

/** \brief Starts the watchdog with a feed now; called once before the plugin system starts. */
void mainWatchdogStart();

/** \brief Main loop pass. */
void mainWatchdogFeed();

/** \brief Starts a pause, see MainWatchdogPause. */
void mainWatchdogPause();

/** \brief Ends a pause started with mainWatchdogPause(). */
void mainWatchdogResume();

/**
 * \brief Whether the last reset was the main watchdog. The first call of a
 *        boot decides and logs it; later calls return the same result.
 * \param stalledMs Optional: time the main loop had not passed, in ms.
 */
bool mainWatchdogBoot(uint32_t* stalledMs = nullptr);

/** \brief Pauses the main watchdog for its lifetime. */
class MainWatchdogPause {
public:
    MainWatchdogPause() { mainWatchdogPause(); }
    ~MainWatchdogPause() { mainWatchdogResume(); }
    MainWatchdogPause(const MainWatchdogPause&) = delete;
    MainWatchdogPause& operator=(const MainWatchdogPause&) = delete;
};

}  // namespace cdc::core
