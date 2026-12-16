/**
 * \file DiagCommands.h
 * \brief DBG subcommands for reset, crash, log, charger, sleep, task, heap
 *        and timing diagnostics, the event ring they share and the main loop
 *        stall report.
 */

#pragma once

#include "EventRing.h"

#include <cstdint>

namespace cdc::agent_debug {

/**
 * \brief Validates the event ring and records the boot (unless the lockdown
 *        hook already did), then registers the sleep callbacks. Called once
 *        from the main task before the main loop.
 */
void diagInit();

/** \brief The event ring in RTC memory. */
const EventRingStore& eventRing();

/** \brief Duration of the most recent main loop period in ms. */
uint32_t lastLoopPeriodMs();

/**
 * \brief Reports a stalled main loop once per stall: the main_stall event line
 *        on USB CDC and a MainStall ring event. Called periodically by
 *        dbg_watch; ignores the time before the first loop pass and light sleep.
 */
void watchMainLoop();

void cmdDbgEvents(const char* args);
void cmdDbgSpans(const char* args);
void cmdDbgCrash(const char* args);
void cmdDbgLog(const char* args);
void cmdDbgCharger(const char* args);
void cmdDbgSleep(const char* args);

/**
 * \brief DBG DEEPSLEEP [seconds]: on the lock screen, replies, then enters the
 *        lock screen's deep sleep as a long press on N does; given seconds
 *        (1 to 86400), the timer wakes it as well.
 */
void cmdDbgDeepSleep(const char* args);
void cmdDbgStrace(const char* args);
void cmdDbgBackstop(const char* args);
void cmdDbgTasks(const char* args);
void cmdDbgMem(const char* args);

}  // namespace cdc::agent_debug
