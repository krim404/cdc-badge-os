/**
 * \file MainWatchdog.cpp
 * \brief Watchdog of the main task, see MainWatchdog.h.
 */

#include "cdc_core/MainWatchdog.h"

#include "cdc_log.h"
#include "esp_attr.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

static const char* TAG = "MainWdt";

namespace cdc::core {

/** \brief Period of the expiry check; the restart comes at most this late. */
static constexpr uint64_t kCheckPeriodUs = 5ULL * 1000 * 1000;

static constexpr uint32_t kUsPerMs = 1000;

/** \brief RTC marker value of a restart by the main watchdog ("MWDT"). */
static constexpr uint32_t kFiredMarker = 0x4D574454;

/** \brief Survives the watchdog's own software reset. */
struct FiredRecord {
    uint32_t marker;
    uint32_t stalledMs;
};
RTC_NOINIT_ATTR static FiredRecord s_fired;

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static MainWatchdogState s_state;
static esp_timer_handle_t s_timer = nullptr;

static uint32_t nowMs() {
    return static_cast<uint32_t>(esp_timer_get_time() / kUsPerMs);
}

/** \brief esp_timer task: restarts the badge once the timeout ran out. */
static void check(void*) {
    const uint32_t now = nowMs();
    portENTER_CRITICAL(&s_lock);
    const bool expired = s_state.expired(now);
    const uint32_t stalledMs = s_state.sinceFeedMs(now);
    portEXIT_CRITICAL(&s_lock);
    if (!expired) return;

    s_fired = {kFiredMarker, stalledMs};
    LOG_E(TAG, "Main loop stalled for %lu ms, restarting", static_cast<unsigned long>(stalledMs));
    console_flush();
    esp_restart();
}

void mainWatchdogStart() {
    mainWatchdogFeed();
    if (s_timer) return;
    const esp_timer_create_args_t args = {
        .callback = check,
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "main_wdt",
        .skip_unhandled_events = true,
    };
    if (esp_timer_create(&args, &s_timer) != ESP_OK ||
        esp_timer_start_periodic(s_timer, kCheckPeriodUs) != ESP_OK) {
        LOG_E(TAG, "Main watchdog not started");
    }
}

void mainWatchdogFeed() {
    const uint32_t now = nowMs();
    portENTER_CRITICAL(&s_lock);
    s_state.feed(now);
    portEXIT_CRITICAL(&s_lock);
}

void mainWatchdogPause() {
    portENTER_CRITICAL(&s_lock);
    s_state.pause();
    portEXIT_CRITICAL(&s_lock);
}

void mainWatchdogResume() {
    const uint32_t now = nowMs();
    portENTER_CRITICAL(&s_lock);
    s_state.resume(now);
    portEXIT_CRITICAL(&s_lock);
}

bool mainWatchdogBoot(uint32_t* stalledMs) {
    static const FiredRecord s_last = [] {
        FiredRecord last = {};
        if (s_fired.marker == kFiredMarker && esp_reset_reason() == ESP_RST_SW) {
            last = s_fired;
            LOG_W(TAG, "Reset by the main-task watchdog: the main loop stalled for %lu ms",
                  static_cast<unsigned long>(last.stalledMs));
        }
        s_fired = {};
        return last;
    }();
    if (stalledMs) *stalledMs = s_last.stalledMs;
    return s_last.marker == kFiredMarker;
}

}  // namespace cdc::core
