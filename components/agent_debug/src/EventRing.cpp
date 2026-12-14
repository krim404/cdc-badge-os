/**
 * \file EventRing.cpp
 * \brief Event ring kept in RTC memory.
 */

#include "EventRing.h"

#include "ChargerDecode.h"

#include <cstring>

namespace cdc::agent_debug {

static_assert(sizeof(DbgEvent) == 16, "DbgEvent layout is part of the RTC store");

static const char* eventTypeName(uint8_t type) {
    switch (static_cast<DbgEventType>(type)) {
        case DbgEventType::Boot:          return "BOOT";
        case DbgEventType::SleepEnter:    return "SLEEP";
        case DbgEventType::Wake:          return "WAKE";
        case DbgEventType::ChargerSample: return "CHARGER";
        case DbgEventType::Lockdown:      return "LOCKDOWN";
        case DbgEventType::MainStall:     return "MAIN_STALL";
        case DbgEventType::MainWatchdog:  return "MAIN_WATCHDOG";
    }
    return "UNKNOWN";
}

bool eventRingValid(const EventRingStore& s) {
    return s.magic == kEventRingMagic && s.version == kEventRingVersion &&
           s.head < kEventRingCapacity && s.count <= kEventRingCapacity;
}

bool eventRingBoot(EventRingStore& s, uint32_t uptimeMs, uint8_t resetReason) {
    const bool kept = eventRingValid(s);
    if (!kept) {
        memset(&s, 0, sizeof(s));
        s.magic = kEventRingMagic;
        s.version = kEventRingVersion;
    }
    const uint32_t lastBeatMs = s.beatMs;
    const uint32_t lastLoopMaxMs = s.loopMaxMs;
    s.beatMs = 0;
    s.loopMaxMs = 0;
    ++s.boot;
    eventRingAppend(s, uptimeMs, DbgEventType::Boot, resetReason, lastBeatMs, lastLoopMaxMs);
    return kept;
}

void eventRingAppend(EventRingStore& s, uint32_t uptimeMs, DbgEventType type,
                     uint8_t a8, uint32_t a, uint32_t b) {
    DbgEvent& e = s.events[s.head % kEventRingCapacity];
    e.uptimeMs = uptimeMs;
    e.boot = s.boot;
    e.type = static_cast<uint8_t>(type);
    e.a8 = a8;
    e.a = a;
    e.b = b;
    s.head = static_cast<uint16_t>((s.head + 1) % kEventRingCapacity);
    if (s.count < kEventRingCapacity) ++s.count;
    ++s.total;
}

size_t eventRingCount(const EventRingStore& s) {
    return s.count < kEventRingCapacity ? s.count : kEventRingCapacity;
}

DbgEvent eventRingAt(const EventRingStore& s, size_t index) {
    const size_t oldest = s.head % kEventRingCapacity + kEventRingCapacity - eventRingCount(s);
    return s.events[(oldest + index) % kEventRingCapacity];
}

void eventRingBeat(EventRingStore& s, uint32_t nowMs, uint32_t periodMs) {
    s.beatMs = nowMs;
    if (periodMs > s.loopMaxMs) s.loopMaxMs = periodMs;
}

void writeEventsJson(core::JsonWriter& w, const EventRingStore& s) {
    w.key("boot");
    w.num(s.boot);
    w.key("total");
    w.num(s.total);
    w.key("events");
    w.beginArray();
    const size_t count = eventRingCount(s);
    for (size_t i = 0; i < count; ++i) {
        const DbgEvent e = eventRingAt(s, i);
        w.beginObject();
        w.key("t");
        w.num(e.uptimeMs);
        w.key("boot");
        w.num(e.boot);
        w.key("type");
        w.str(eventTypeName(e.type));
        w.key("a8");
        w.num(e.a8);
        w.key("a");
        w.num(e.a);
        w.key("b");
        w.num(e.b);
        if (static_cast<DbgEventType>(e.type) == DbgEventType::ChargerSample) {
            writeChargerSampleJson(w, {e.a, e.b});
        }
        w.endObject();
    }
    w.endArray();
}

}  // namespace cdc::agent_debug
