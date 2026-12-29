/**
 * \file PluginCallGuard.cpp
 * \brief Ends plugin calls that exceed the limits of PluginCallLimit.h.
 */

#include "PluginCallGuard.h"

#include "cdc_core/MainWatchdog.h"
#include "cdc_log.h"
#include "esp_timer.h"
#include "plugin_manager/Plugin.h"
#include "plugin_manager/PluginCallLimit.h"
#include "plugin_manager/PluginManager.h"

#include <mutex>

namespace cdc::plugin_manager {

static_assert(kPluginMainTotalMaxMs < core::kMainWatchdogTimeoutMs,
              "a plugin call ends before the main watchdog restarts the badge");

namespace {

const char* TAG = "PLG_CALL";

constexpr uint64_t kCheckPeriodUs = 250 * 1000;
constexpr int64_t  kUsPerMs = 1000;

std::mutex         s_mutex;              // guards the variables below
PluginCallClock    s_clock;
Plugin*            s_running = nullptr;  // plugin of the innermost running call
esp_timer_handle_t s_timer = nullptr;

uint32_t nowMs() { return static_cast<uint32_t>(esp_timer_get_time() / kUsPerMs); }

void check(void*)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_running && s_clock.expired(nowMs())) s_running->terminate("call time limit exceeded");
}

void startTimer()
{
    if (!s_timer) {
        esp_timer_create_args_t args{};
        args.callback = &check;
        args.name = "plg_call";
        args.skip_unhandled_events = true;
        if (esp_timer_create(&args, &s_timer) != ESP_OK) s_timer = nullptr;
    }
    if (!s_timer || esp_timer_start_periodic(s_timer, kCheckPeriodUs) != ESP_OK) {
        LOG_E(TAG, "plugin call runs without a time limit");
    }
}

}  // namespace

PluginCallGuard::PluginCallGuard(Plugin& plugin, bool entering)
{
    const bool onMainTask = !PluginManager::instance().onTickTask();
    std::lock_guard<std::mutex> lock(s_mutex);
    outer_ = s_running;
    s_running = &plugin;
    if (outer_) return;
    s_clock.begin(pluginCallLimits(onMainTask, entering), nowMs());
    startTimer();
}

PluginCallGuard::~PluginCallGuard()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_running = outer_;
    if (!outer_ && s_timer) (void)esp_timer_stop(s_timer);
}

PluginCallWait::PluginCallWait()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_clock.beginWait(nowMs());
}

PluginCallWait::~PluginCallWait()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_clock.endWait(nowMs());
}

}  // namespace cdc::plugin_manager
