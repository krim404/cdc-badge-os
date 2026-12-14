#pragma once

#include "cdc_core/feature_flags.h"

#include <cstdint>

namespace cdc::core {

/** \brief Battery state the firmware acts on, in order of falling charge. */
enum class BatteryLevel : uint8_t {
    NORMAL,    ///< No action.
    LOW,       ///< Notice: connect USB soon.
    CRITICAL,  ///< Lock and deep sleep with key and alarm wakeup.
    EMPTY,     ///< Lock and deep sleep with key wakeup only.
};

/**
 * \brief Battery level from battery voltage samples, with confirmation and
 *        hysteresis (thresholds in feature_flags.h).
 *
 * A deeper level is entered after FEATURE_BATTERY_CONFIRM_SAMPLES consecutive
 * samples below the current level's next threshold; it is the shallowest
 * level those samples reached. The level rises one step for every threshold
 * a sample reaches plus FEATURE_BATTERY_HYSTERESIS_MV. External power resets
 * the level to NORMAL. A sample of 0 mV (no ADC result, which the charger
 * gives on battery below its minimum system voltage) counts as CRITICAL.
 */
class BatteryPolicy {
public:
    /**
     * \brief Feeds one sample.
     * \param batteryMv Battery voltage in mV, 0 when the charger gave none.
     * \param externalPower USB power is present; the sample is ignored.
     * \return The level after the sample.
     */
    BatteryLevel update(uint16_t batteryMv, bool externalPower) {
        if (externalPower) {
            level_ = BatteryLevel::NORMAL;
            pending_ = 0;
            return level_;
        }
        const BatteryLevel sampled = batteryMv == 0 ? BatteryLevel::CRITICAL : levelBelow(batteryMv);
        if (sampled > level_) {
            pendingLevel_ = pending_ == 0 || sampled < pendingLevel_ ? sampled : pendingLevel_;
            if (++pending_ >= FEATURE_BATTERY_CONFIRM_SAMPLES) {
                level_ = pendingLevel_;
                pending_ = 0;
            }
            return level_;
        }
        pending_ = 0;
        while (level_ != BatteryLevel::NORMAL &&
               batteryMv >= enterMv(level_) + FEATURE_BATTERY_HYSTERESIS_MV) {
            level_ = static_cast<BatteryLevel>(static_cast<uint8_t>(level_) - 1);
        }
        return level_;
    }

    /** \brief Current level. */
    BatteryLevel level() const { return level_; }

private:
    /** \brief Threshold below which \p level is entered. */
    static constexpr uint16_t enterMv(BatteryLevel level) {
        switch (level) {
            case BatteryLevel::LOW:      return FEATURE_BATTERY_LOW_MV;
            case BatteryLevel::CRITICAL: return FEATURE_BATTERY_CRITICAL_MV;
            case BatteryLevel::EMPTY:    return FEATURE_BATTERY_EMPTY_MV;
            default:                     return 0;
        }
    }

    /** \brief Deepest level whose threshold \p mv is below. */
    static constexpr BatteryLevel levelBelow(uint16_t mv) {
        if (mv < FEATURE_BATTERY_EMPTY_MV) return BatteryLevel::EMPTY;
        if (mv < FEATURE_BATTERY_CRITICAL_MV) return BatteryLevel::CRITICAL;
        if (mv < FEATURE_BATTERY_LOW_MV) return BatteryLevel::LOW;
        return BatteryLevel::NORMAL;
    }

    static_assert(FEATURE_BATTERY_LOW_MV > FEATURE_BATTERY_CRITICAL_MV + FEATURE_BATTERY_HYSTERESIS_MV &&
                      FEATURE_BATTERY_CRITICAL_MV > FEATURE_BATTERY_EMPTY_MV + FEATURE_BATTERY_HYSTERESIS_MV,
                  "battery thresholds must be apart by more than the hysteresis");
    static_assert(FEATURE_BATTERY_CONFIRM_SAMPLES > 0, "battery confirmation needs a sample");

    BatteryLevel level_ = BatteryLevel::NORMAL;
    BatteryLevel pendingLevel_ = BatteryLevel::NORMAL;
    uint8_t pending_ = 0;
};

} // namespace cdc::core
