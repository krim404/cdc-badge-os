/**
 * \file MainWatchdog.cpp
 * \brief Watchdog of the main task, see MainWatchdog.h.
 */

#include "cdc_core/MainWatchdog.h"

#include "cdc_log.h"
#include "esp_attr.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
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
/** \brief TWDT user fed by every check(); a blocked esp_timer task starves it. */
static esp_task_wdt_user_handle_t s_twdtUser = nullptr;

static uint32_t nowMs() {
    return static_cast<uint32_t>(esp_timer_get_time() / kUsPerMs);
}

/**
 * \brief esp_timer task: feeds the TWDT and aborts once the timeout ran out.
 *        The abort writes a core dump and restarts; nothing here waits for a
 *        lock the stalled task may hold.
 */
static void check(void*) {
    if (s_twdtUser) esp_task_wdt_reset_user(s_twdtUser);
    const uint32_t now = nowMs();
    portENTER_CRITICAL(&s_lock);
    const bool expired = s_state.expired(now);
    const uint32_t stalledMs = s_state.sinceFeedMs(now);
    portEXIT_CRITICAL(&s_lock);
    if (!expired) return;

    s_fired = {kFiredMarker, stalledMs};
    esp_system_abort("main loop stalled");
}

void mainWatchdogStart() {
    mainWatchdogFeed();
    if (s_timer) return;
    if (esp_task_wdt_add_user("main_wdt", &s_twdtUser) != ESP_OK) {
        s_twdtUser = nullptr;
        LOG_E(TAG, "Main watchdog not supervised by the TWDT");
    }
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
        if (s_fired.marker == kFiredMarker && esp_reset_reason() == ESP_RST_PANIC) {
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
