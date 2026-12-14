/**
 * \file SleepBackstop.cpp
 * \brief RTC watchdog backstop of the lock-screen light sleep.
 */

#include "cdc_core/SleepBackstop.h"

#include "cdc_core/SleepTrace.h"
#include "cdc_log.h"
#include "esp_attr.h"
#include "esp_private/esp_clk.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "hal/rwdt_ll.h"
#include "hal/wdt_hal.h"
#include "soc/rtc.h"

static const char* TAG = "Backstop";

namespace cdc::core {

/** \brief RTC marker value while the backstop is armed ("BSTP"). */
static constexpr uint32_t kArmedMarker = 0x42535450;

/** \brief Largest stage timeout of the RTC watchdog in slow clock ticks. */
static constexpr uint64_t kMaxTicks = UINT32_MAX;

static constexpr uint64_t kUsPerSecond = 1000000;

/** \brief Bit of the BackstopArmed trace argument set when the backstop counts in sleep. */
static constexpr uint32_t kTraceCountsInSleep = 1u << 31;

/** \brief kArmedMarker while armed; survives the backstop's own reset. */
RTC_NOINIT_ATTR static uint32_t s_armedMarker;

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_armed = false;

void sleepBackstopArmForTimer(uint64_t timerS) {
    const uint64_t maxS = rtc_time_slowclk_to_us(kMaxTicks, esp_clk_slowclk_cal_get()) / kUsPerSecond;
    const SleepBackstopPlan plan = sleepBackstopPlan(timerS, maxS);
    sleepBackstopArm(plan.seconds, plan.countsInSleep);
}

void sleepBackstopArm(uint32_t seconds, bool countsInSleep) {
    // The calibrated slow clock period is the one the RTC timer wakeup uses.
    const uint64_t us = static_cast<uint64_t>(seconds ? seconds : 1) * kUsPerSecond;
    const uint64_t ticks = rtc_time_us_to_slowclk(us, esp_clk_slowclk_cal_get());
    wdt_hal_context_t ctx = RWDT_HAL_CONTEXT_DEFAULT();
    portENTER_CRITICAL(&s_lock);
    wdt_hal_init(&ctx, WDT_RWDT, 0, false);
    wdt_hal_write_protect_disable(&ctx);
    wdt_hal_config_stage(&ctx, WDT_STAGE0, static_cast<uint32_t>(ticks > kMaxTicks ? kMaxTicks : ticks),
                         WDT_STAGE_ACTION_RESET_SYSTEM);
    rwdt_ll_set_pause_in_sleep_en(ctx.rwdt_dev, !countsInSleep);
    wdt_hal_enable(&ctx);
    wdt_hal_write_protect_enable(&ctx);
    s_armed = true;
    s_armedMarker = kArmedMarker;
    portEXIT_CRITICAL(&s_lock);
    CDC_SLEEP_STAGE(BackstopArmed, seconds | (countsInSleep ? kTraceCountsInSleep : 0));
}

void sleepBackstopDisarm() {
    wdt_hal_context_t ctx = RWDT_HAL_CONTEXT_DEFAULT();
    portENTER_CRITICAL(&s_lock);
    wdt_hal_write_protect_disable(&ctx);
    wdt_hal_disable(&ctx);
    wdt_hal_write_protect_enable(&ctx);
    s_armed = false;
    s_armedMarker = 0;
    portEXIT_CRITICAL(&s_lock);
}

bool sleepBackstopArmed() {
    return s_armed;
}

bool sleepBackstopBoot() {
    static const bool s_fired = [] {
        const bool fired = s_armedMarker == kArmedMarker && esp_reset_reason() == ESP_RST_WDT;
        s_armedMarker = 0;
        if (fired) LOG_W(TAG, "Reset by the sleep backstop: a light sleep or its wakeup did not return");
        return fired;
    }();
    return s_fired;
}

}  // namespace cdc::core
