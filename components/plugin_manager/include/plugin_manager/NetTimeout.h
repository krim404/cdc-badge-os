/**
 * \file NetTimeout.h
 * \brief Bounds for the per-call timeouts plugins pass to the HTTP and
 *        socket host functions.
 *
 * Header-only and free of ESP-IDF dependencies.
 */
#pragma once

#include <cstdint>

namespace cdc::plugin_manager {

/// Timeout used when a plugin passes 0.
inline constexpr uint32_t NET_DEFAULT_TIMEOUT_MS = 5000;

/// Largest timeout a plugin may request for one network operation.
inline constexpr uint32_t NET_MAX_TIMEOUT_MS = 30000;

/// Plugin-supplied timeout mapped into 1..NET_MAX_TIMEOUT_MS.
inline uint32_t clampNetTimeout(uint32_t timeout_ms)
{
    if (timeout_ms == 0) return NET_DEFAULT_TIMEOUT_MS;
    return timeout_ms < NET_MAX_TIMEOUT_MS ? timeout_ms : NET_MAX_TIMEOUT_MS;
}

}  // namespace cdc::plugin_manager
