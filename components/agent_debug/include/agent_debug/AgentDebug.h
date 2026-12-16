/**
 * \file AgentDebug.h
 * \brief Agent debug interface: the DBG serial command and the crash-loop
 *        escape.
 *
 * Lets a host program read the screen, inject key presses and key sequences
 * and query UI, reset, crash, charger, sleep, timing, BLE, secure element,
 * USB and plugin state over USB CDC, and reports a stalled main loop. Built
 * in the cdc_badge_agent environment only.
 */

#pragma once

namespace cdc::agent_debug {

/**
 * \brief Crash-loop escape, called first in app_main: counts the boot and
 *        restarts into the ROM download mode after too many boots that did
 *        not reach the main loop; otherwise arms the boot deadline.
 */
void bootGuardStart();

/**
 * \brief Registers the DBG command, validates the event ring in RTC memory,
 *        records the boot, registers the sleep callbacks and starts the task
 *        dbg_watch one priority level above the calling task.
 */
void registerAgentDebugCommands();

/**
 * \brief Main loop hook, called once per pass after the UI was processed:
 *        marks the boot as good on the first pass, records the loop period,
 *        drops an unserved sleep request and runs the charger watch.
 */
void onMainLoop();

/**
 * \brief Lockdown hook, called from the main task before the lockdown sleep,
 *        at boot or from the main loop: records the Lockdown event (after the
 *        Boot event of this boot) and counts the boot as having reached the
 *        main loop, so a lockdown is not taken for a crash loop.
 */
void onLockdown();

/**
 * \brief Boot sleep hook, called before a boot enters deep sleep ahead of the
 *        main loop on a low battery: counts the boot as having reached the
 *        main loop, so the sleep is not taken for a crash loop.
 */
void onBootSleep();

/**
 * \brief Records the boot step that starts now in RTC memory; the first main
 *        loop pass records "loop".
 * \param name Step name, at most 23 characters are kept.
 */
void bootStage(const char* name);

/**
 * \brief Last boot step of the previous boot.
 * \return Step name, nullptr if the previous boot reached its main loop or no
 *         step was recorded.
 */
const char* stuckBootStage();

}  // namespace cdc::agent_debug
