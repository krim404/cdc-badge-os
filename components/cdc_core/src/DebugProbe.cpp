/**
 * \file DebugProbe.cpp
 * \brief Span table and lock-holder lookup of the agent debug interface.
 */

#include "cdc_core/DebugProbe.h"

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include <cstring>

#if !FEATURE_AGENT_DEBUG
#error "DebugProbe.cpp requires FEATURE_AGENT_DEBUG (env cdc_badge_agent)"
#endif

namespace cdc::core {

static DebugSpanStats s_spans[kDebugSpanCapacity] = {};
static size_t s_spanCount = 0;
static uint32_t s_spanDropped = 0;
static portMUX_TYPE s_spanLock = portMUX_INITIALIZER_UNLOCKED;

void debugSpanRecord(const char* name, uint32_t us) {
    portENTER_CRITICAL(&s_spanLock);
    DebugSpanStats* entry = nullptr;
    for (size_t i = 0; i < s_spanCount && !entry; ++i) {
        if (strcmp(s_spans[i].name, name) == 0) entry = &s_spans[i];
    }
    if (!entry && s_spanCount < kDebugSpanCapacity) {
        entry = &s_spans[s_spanCount++];
        *entry = {name, 0, 0, 0};
    }
    if (entry) {
        ++entry->count;
        entry->lastUs = us;
        if (us > entry->maxUs) entry->maxUs = us;
    } else {
        ++s_spanDropped;
    }
    portEXIT_CRITICAL(&s_spanLock);
}

size_t debugSpanSnapshot(DebugSpanStats (&out)[kDebugSpanCapacity], uint32_t& dropped) {
    portENTER_CRITICAL(&s_spanLock);
    const size_t count = s_spanCount;
    memcpy(out, s_spans, count * sizeof(DebugSpanStats));
    dropped = s_spanDropped;
    portEXIT_CRITICAL(&s_spanLock);
    return count;
}

DebugSpan::DebugSpan(const char* name) : name_(name), startUs_(esp_timer_get_time()) {}

DebugSpan::~DebugSpan() {
    const int64_t us = esp_timer_get_time() - startUs_;
    debugSpanRecord(name_, us > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(us));
}

const char* debugMutexHolderName(void* mutex) {
    if (!mutex) return nullptr;
    TaskHandle_t holder = xSemaphoreGetMutexHolder(static_cast<SemaphoreHandle_t>(mutex));
    return holder ? pcTaskGetName(holder) : nullptr;
}

}  // namespace cdc::core
