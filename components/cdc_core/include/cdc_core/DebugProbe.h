/**
 * \file DebugProbe.h
 * \brief Timing probes and lock-holder lookup for the agent debug interface.
 *
 * CDC_DBG_SPAN(name) measures the time from its declaration to the end of the
 * enclosing scope and records it under `name` (a string literal): number of
 * measurements, last and longest duration. DBG SPANS reports the table.
 * Without FEATURE_AGENT_DEBUG the macro expands to nothing.
 */

#pragma once

#include "cdc_core/feature_flags.h"

#if FEATURE_AGENT_DEBUG

#include <cstddef>
#include <cstdint>

namespace cdc::core {

/** \brief Number of distinct span names the table holds. */
static constexpr size_t kDebugSpanCapacity = 8;

/** \brief Statistics of one span name. */
struct DebugSpanStats {
    const char* name;  ///< Name passed to CDC_DBG_SPAN.
    uint32_t count;    ///< Number of measurements.
    uint32_t lastUs;   ///< Duration of the latest measurement in microseconds.
    uint32_t maxUs;    ///< Longest measurement in microseconds.
};

/**
 * \brief Records one measured duration; callable from any task.
 * \param name String literal naming the span.
 * \param us Duration in microseconds.
 */
void debugSpanRecord(const char* name, uint32_t us);

/**
 * \brief Copies the span table.
 * \param out Receives the entries in the order the names were first recorded.
 * \param dropped Receives the number of measurements dropped because the
 *        table already held kDebugSpanCapacity other names.
 * \return Number of entries written.
 */
size_t debugSpanSnapshot(DebugSpanStats (&out)[kDebugSpanCapacity], uint32_t& dropped);

/** \brief Measures its own lifetime; see CDC_DBG_SPAN. */
class DebugSpan {
public:
    explicit DebugSpan(const char* name);
    ~DebugSpan();
    DebugSpan(const DebugSpan&) = delete;
    DebugSpan& operator=(const DebugSpan&) = delete;

private:
    const char* name_;
    int64_t startUs_;
};

/**
 * \brief Name of the task that holds a FreeRTOS mutex.
 * \param mutex SemaphoreHandle_t of a mutex or recursive mutex, may be null.
 * \return Task name, or nullptr while the mutex is free or null.
 */
const char* debugMutexHolderName(void* mutex);

}  // namespace cdc::core

#define CDC_DBG_SPAN_JOIN2(a, b) a##b
#define CDC_DBG_SPAN_JOIN(a, b) CDC_DBG_SPAN_JOIN2(a, b)
#define CDC_DBG_SPAN(name) ::cdc::core::DebugSpan CDC_DBG_SPAN_JOIN(cdcDbgSpan, __LINE__)(name)

#else

#define CDC_DBG_SPAN(name) static_cast<void>(0)

#endif
