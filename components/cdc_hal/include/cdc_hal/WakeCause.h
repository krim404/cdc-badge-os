#pragma once

#include "esp_sleep.h"

#include <cstdint>
#include <initializer_list>

namespace cdc::hal {

/**
 * \brief The source of the last wake-up from sleep. When several sources woke
 *        the chip, the first of timer, GPIO, EXT0 and EXT1 counts, else the
 *        lowest one; ESP_SLEEP_WAKEUP_UNDEFINED without a wake-up.
 */
inline esp_sleep_wakeup_cause_t wakeCause() {
    const uint32_t causes = esp_sleep_get_wakeup_causes();
    for (const auto cause : {ESP_SLEEP_WAKEUP_TIMER, ESP_SLEEP_WAKEUP_GPIO, ESP_SLEEP_WAKEUP_EXT0,
                             ESP_SLEEP_WAKEUP_EXT1}) {
        if (causes & (1u << cause)) return cause;
    }
    for (int cause = ESP_SLEEP_WAKEUP_UNDEFINED + 1; cause < 32; ++cause) {
        if (causes & (1u << cause)) return static_cast<esp_sleep_wakeup_cause_t>(cause);
    }
    return ESP_SLEEP_WAKEUP_UNDEFINED;
}

}  // namespace cdc::hal
