/**
 * \file EventRing.h
 * \brief Event ring kept in RTC memory: boot, sleep, wake, charger,
 *        lockdown and main loop stall events.
 *
 * The store survives software reset, panic and watchdog reset. After power-on
 * its memory holds arbitrary bytes; eventRingBoot() validates it and every
 * read clamps the stored indices. The functions do not lock; the caller
 * serializes access to a store.
 */

#pragma once

#include "cdc_core/JsonWriter.h"

#include <cstddef>
#include <cstdint>

namespace cdc::agent_debug {

/** \brief Validity marker of an initialized store ("DBGR"). */
static constexpr uint32_t kEventRingMagic = 0x44424752;

/** \brief Layout version of EventRingStore. */
static constexpr uint16_t kEventRingVersion = 1;

/** \brief Number of events the ring holds. */
static constexpr size_t kEventRingCapacity = 32;

enum class DbgEventType : uint8_t {
    Boot = 0,           ///< a8: reset reason, a: last main loop uptime of the previous boot (ms), b: its longest loop period (ms)
    SleepEnter = 1,     ///< a8: 1 for a DBG SLEEP request, a: armed wakeup timer in seconds
    Wake = 2,           ///< a8: wakeup cause, a: time asleep in ms
    ChargerSample = 3,  ///< a8: ChargerSamplePhase, a and b: see packChargerSample()
    Lockdown = 4,       ///< a8: cdc::core::LockdownReason, a: address of the detail string in the firmware image, 0 without detail
    MainStall = 5,      ///< a8: StallHolder bits of the locks held at detection, a: time since the last main loop pass (ms)
    MainWatchdog = 6,   ///< Boot after a restart by the main-task watchdog; a: time the main loop had not passed (ms)
};

/** \brief Bits of a MainStall event naming the locks held when the stall was detected. */
enum StallHolder : uint8_t {
    kStallHolderViewStack = 1 << 0,   ///< View stack mutex
    kStallHolderPluginCall = 1 << 1,  ///< Plugin call lock
    kStallHolderPanel = 1 << 2,       ///< E-paper panel lock
};

struct DbgEvent {
    uint32_t uptimeMs;
    uint16_t boot;
    uint8_t type;
    uint8_t a8;
    uint32_t a;
    uint32_t b;
};

struct EventRingStore {
    uint32_t magic;
    uint16_t version;
    uint16_t boot;       ///< Boot counter, incremented by eventRingBoot().
    uint16_t head;       ///< Next write index.
    uint16_t count;      ///< Number of valid events.
    uint32_t total;      ///< Events appended since the store was created.
    uint32_t beatMs;     ///< Uptime of the last main loop pass of this boot.
    uint32_t loopMaxMs;  ///< Longest main loop period of this boot.
    DbgEvent events[kEventRingCapacity];
};

/** \brief Returns whether the store holds a valid header. */
bool eventRingValid(const EventRingStore& s);

/**
 * \brief Validates the store, counts the boot and appends the Boot event.
 * \param s Store, possibly holding arbitrary bytes.
 * \param uptimeMs Current uptime.
 * \param resetReason Reset reason code stored in the Boot event.
 * \return false if the store was invalid and has been created empty.
 */
bool eventRingBoot(EventRingStore& s, uint32_t uptimeMs, uint8_t resetReason);

/** \brief Appends one event, overwriting the oldest when full. */
void eventRingAppend(EventRingStore& s, uint32_t uptimeMs, DbgEventType type,
                     uint8_t a8, uint32_t a, uint32_t b);

/** \brief Number of stored events, at most kEventRingCapacity. */
size_t eventRingCount(const EventRingStore& s);

/**
 * \brief Returns a stored event.
 * \param index 0 is the oldest event; must be below eventRingCount().
 */
DbgEvent eventRingAt(const EventRingStore& s, size_t index);

/**
 * \brief Records one main loop pass.
 * \param nowMs Current uptime.
 * \param periodMs Time since the previous pass.
 */
void eventRingBeat(EventRingStore& s, uint32_t nowMs, uint32_t periodMs);

/**
 * \brief Writes "boot", "total" and the "events" array, oldest first.
 *
 * A ChargerSample event also carries the fields of writeChargerSampleJson().
 */
void writeEventsJson(core::JsonWriter& w, const EventRingStore& s);

}  // namespace cdc::agent_debug
