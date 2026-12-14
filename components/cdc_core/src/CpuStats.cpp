#include "cdc_core/CpuStats.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"

namespace cdc::core {

bool CpuStats::sample(uint64_t& idleUs, uint64_t& wallUs)
{
#if (configGENERATE_RUN_TIME_STATS == 1) && (INCLUDE_xTaskGetIdleTaskHandle == 1)
    uint64_t idle = 0;
    for (BaseType_t core = 0; core < configNUMBER_OF_CORES; ++core) {
        idle += ulTaskGetIdleRunTimeCounterForCore(core);
    }

    idleUs = idle;
    wallUs = static_cast<uint64_t>(esp_timer_get_time());
    return true;
#else
    (void)idleUs;
    (void)wallUs;
    return false;
#endif
}

uint8_t CpuStats::loadOverWindow(uint32_t windowMs)
{
    uint64_t idle0, wall0, idle1, wall1;
    if (!sample(idle0, wall0)) return 0;
    vTaskDelay(pdMS_TO_TICKS(windowMs));
    if (!sample(idle1, wall1)) return 0;

    uint64_t wallDelta = (wall1 - wall0) * static_cast<uint64_t>(configNUMBER_OF_CORES);
    if (wallDelta == 0) return 0;
    uint64_t idleDelta = idle1 - idle0;
    if (idleDelta > wallDelta) idleDelta = wallDelta;  // clamp counter-wrap glitch
    return static_cast<uint8_t>(100 - (idleDelta * 100) / wallDelta);
}

} // namespace cdc::core
