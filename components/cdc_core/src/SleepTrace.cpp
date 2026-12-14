/**
 * \file SleepTrace.cpp
 * \brief Lock-screen sleep stage trace in RTC memory.
 */

#include "cdc_core/SleepTrace.h"

#include "cdc_core/SleepBackstop.h"
#include "esp_attr.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

#include <cstring>

#if !FEATURE_AGENT_DEBUG
#error "SleepTrace.cpp requires FEATURE_AGENT_DEBUG (env cdc_badge_agent)"
#endif

namespace cdc::core {

/** \brief Validity marker of an initialized store ("SLPT"). */
static constexpr uint32_t kSleepTraceMagic = 0x534C5054;

/** \brief Layout version of SleepTraceStore. */
static constexpr uint16_t kSleepTraceVersion = 1;

static constexpr uint32_t kUsPerMs = 1000;

struct SleepTraceStore {
    uint32_t magic;
    uint16_t version;
    uint16_t boot;
    uint16_t head;
    uint16_t count;
    uint32_t total;
    uint32_t backstopArms;
    SleepTraceEntry entries[kSleepTraceCapacity];
};

RTC_NOINIT_ATTR static SleepTraceStore s_store;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

static bool storeValid() {
    return s_store.magic == kSleepTraceMagic && s_store.version == kSleepTraceVersion &&
           s_store.head < kSleepTraceCapacity && s_store.count <= kSleepTraceCapacity;
}

bool sleepTraceBoot() {
    portENTER_CRITICAL(&s_lock);
    const bool kept = storeValid();
    if (!kept) {
        memset(&s_store, 0, sizeof(s_store));
        s_store.magic = kSleepTraceMagic;
        s_store.version = kSleepTraceVersion;
    }
    ++s_store.boot;
    portEXIT_CRITICAL(&s_lock);
    return kept;
}

void sleepTraceStage(SleepStage stage, uint32_t arg) {
    const uint32_t nowMs = static_cast<uint32_t>(esp_timer_get_time() / kUsPerMs);
    portENTER_CRITICAL(&s_lock);
    if (storeValid()) {
        SleepTraceEntry& e = s_store.entries[s_store.head];
        e = {nowMs, arg, s_store.boot, static_cast<uint8_t>(stage), 0};
        s_store.head = static_cast<uint16_t>((s_store.head + 1) % kSleepTraceCapacity);
        if (s_store.count < kSleepTraceCapacity) ++s_store.count;
        ++s_store.total;
        if (stage == SleepStage::BackstopArmed) ++s_store.backstopArms;
    }
    portEXIT_CRITICAL(&s_lock);
}

void sleepTraceSnapshot(SleepTraceSnapshot& out) {
    portENTER_CRITICAL(&s_lock);
    const bool valid = storeValid();
    out.boot = valid ? s_store.boot : 0;
    out.total = valid ? s_store.total : 0;
    out.backstopArms = valid ? s_store.backstopArms : 0;
    out.backstopArmed = sleepBackstopArmed();
    out.count = valid ? s_store.count : 0;
    const size_t oldest = (s_store.head + kSleepTraceCapacity - out.count) % kSleepTraceCapacity;
    for (size_t i = 0; i < out.count; ++i) {
        out.entries[i] = s_store.entries[(oldest + i) % kSleepTraceCapacity];
    }
    portEXIT_CRITICAL(&s_lock);
}

}  // namespace cdc::core
