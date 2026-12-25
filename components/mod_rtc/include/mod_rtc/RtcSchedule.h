#pragma once

#include <cstdint>

namespace cdc::mod_rtc {

/** \brief Shortest time between two reads of the DS3231 while unlocked. */
constexpr uint32_t CHECK_INTERVAL_MS = 60u * 1000u;
/** \brief Time between two drift corrections from the DS3231. */
constexpr uint32_t DRIFT_SYNC_INTERVAL_MS = 24u * 60u * 60u * 1000u;

/**
 * \brief Whether a read of the DS3231 is due: none yet, or
 *        \ref CHECK_INTERVAL_MS since \p lastCheckMs. Uptimes in ms; the
 *        difference stays right across the wrap of the 32-bit counter.
 */
constexpr bool checkDue(bool checked, uint32_t nowMs, uint32_t lastCheckMs) {
    return !checked || nowMs - lastCheckMs >= CHECK_INTERVAL_MS;
}

/**
 * \brief Whether the drift correction is due: the DS3231 was found and
 *        \ref DRIFT_SYNC_INTERVAL_MS passed since \p lastLoadMs.
 */
constexpr bool driftSyncDue(bool found, uint32_t nowMs, uint32_t lastLoadMs) {
    return found && nowMs - lastLoadMs >= DRIFT_SYNC_INTERVAL_MS;
}

} // namespace cdc::mod_rtc
