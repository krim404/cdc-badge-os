/**
 * \file SleepTrace.h
 * \brief Lock-screen sleep stage trace of the agent debug interface.
 *
 * CDC_SLEEP_STAGE(stage, arg) records one step of the lock-screen sleep path
 * in RTC memory, which survives every reset except power-on. Without
 * FEATURE_AGENT_DEBUG the macro expands to nothing.
 */

#pragma once

#include "cdc_core/feature_flags.h"

#if FEATURE_AGENT_DEBUG

#include <cstddef>
#include <cstdint>

namespace cdc::core {

/** \brief Steps of the lock-screen sleep path, in the order they run. */
enum class SleepStage : uint8_t {
    LoopEnter = 1,  ///< Sleep loop entered; arg: 1 for a one-shot sleep
    IconRendered,   ///< Sleep icon rendered and flushed
    TimerArmed,     ///< Regular timer wakeup armed; arg: seconds, 0 without timer
    PreCallbacks,   ///< Pre-sleep callbacks returned
    GpioPrepared,   ///< Keypad and charger interrupts disabled
    GpioArmed,      ///< GPIO level wakeup armed
    SleepStart,     ///< esp_light_sleep_start() called; arg: sleeps since boot
    SleepReturn,    ///< esp_light_sleep_start() returned; arg: esp_err_t | wakeup cause << 16
    KeypadSampled,  ///< arg: bit 0 keypad wakeup, bit 1 keypad IRQ level, bit 2 charger IRQ level
    GpioRecovered,  ///< Keypad and charger recovered; arg: 1 if the charger reports USB power
    WakeCallbacks,  ///< Wakeup callbacks returned
    Decided,        ///< Loop decision; arg: see SleepManager::handleWakeup()
    Refreshed,      ///< Refresh-only wakeup rendered
    LoopExit,       ///< Sleep loop left
    Reenumerated,   ///< After the USB re-enumeration step; arg: bit 0 it ran, bit 1 a BLE link was up
    MainLoop,       ///< First main loop pass after a sleep
    BackstopArmed,  ///< Sleep backstop armed; arg: timeout in seconds, bit 31 set if it counts in sleep
    BackstopReset,  ///< Boot after a reset by the sleep backstop
    BeaconWindow,   ///< Beacon search window in the sleep loop ran; arg: bit 0 new badge, bit 1 a peer connected, bits 16 to 31 scan time in ms
    UsbMount,       ///< End of the USB watch after a sleep; arg: bit 0 a host configured the badge since the sleep began, bits 16 to 31 ms since the first main loop pass
};

/** \brief One recorded stage. */
struct SleepTraceEntry {
    uint32_t uptimeMs;
    uint32_t arg;
    uint16_t boot;  ///< Boot number of the store when the stage ran.
    uint8_t stage;  ///< SleepStage value.
    uint8_t reserved;
};

/** \brief Number of stages the trace keeps. */
static constexpr size_t kSleepTraceCapacity = 48;

/** \brief Copy of the trace, oldest entry first. */
struct SleepTraceSnapshot {
    uint16_t boot;           ///< Boots since the store was created, this one included.
    uint32_t total;          ///< Stages recorded since the store was created.
    uint32_t backstopArms;   ///< BackstopArmed stages since the store was created.
    bool backstopArmed;      ///< Backstop armed when the snapshot was taken.
    size_t count;
    SleepTraceEntry entries[kSleepTraceCapacity];
};

/**
 * \brief Validates the store and counts this boot. Call once per boot before
 *        the first stage.
 * \return false if the store was invalid and has been created empty.
 */
bool sleepTraceBoot();

/**
 * \brief Records a stage.
 * \param stage Stage reached.
 * \param arg Stage detail.
 */
void sleepTraceStage(SleepStage stage, uint32_t arg);

/** \brief Copies the trace. */
void sleepTraceSnapshot(SleepTraceSnapshot& out);

}  // namespace cdc::core

#define CDC_SLEEP_STAGE(stage, arg) ::cdc::core::sleepTraceStage(::cdc::core::SleepStage::stage, (arg))

#else

#define CDC_SLEEP_STAGE(stage, arg) static_cast<void>(0)

#endif
