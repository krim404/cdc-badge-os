#pragma once

#include <cstdint>
#include <ctime>

namespace cdc::mod_rtc {

/** \brief Shortest time between two reads of the DS3231 while unlocked. */
constexpr uint32_t CHECK_INTERVAL_MS = 60u * 1000u;
/** \brief Time between two drift corrections from the DS3231. */
constexpr uint32_t DRIFT_SYNC_INTERVAL_MS = 24u * 60u * 60u * 1000u;
/** \brief Largest difference a drift correction applies, seconds. */
constexpr time_t MAX_DRIFT_CORRECTION_S = 15 * 60;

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

/** \brief Whether a drift correction may apply \p drift seconds. */
constexpr bool driftCorrectable(time_t drift) {
    return drift >= -MAX_DRIFT_CORRECTION_S && drift <= MAX_DRIFT_CORRECTION_S;
}

} // namespace cdc::mod_rtc
