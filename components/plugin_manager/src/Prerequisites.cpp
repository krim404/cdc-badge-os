#include "plugin_manager/Prerequisites.h"
#include "cdc_hal/IPowerManager.h"
#include "cdc_hal/IRtc.h"
#include "cdc_os_ui/WifiHandlers.h"
#include "cdc_core/ModuleRegistry.h"
#include "plugin_manager/host_api.h"
#include "cdc_log.h"

#include "esp_heap_caps.h"

#include <cstdlib>

namespace cdc::plugin_manager {

static const char* TAG = "PLG_PRE";

namespace {

int as_int(const std::map<std::string, std::string>& params,
           const std::string& key, int dflt)
{
    auto it = params.find(key);
    if (it == params.end()) return dflt;
    return std::atoi(it->second.c_str());
}

// Each check returns HOST_OK when the condition holds, else the HOST_ERR_*
// code passed to plugin_on_prerequisite_failed.

int prereq_wifi_connected(const Plugin& plugin, const PrerequisiteSpec&)
{
    if (!plugin.manifest().capabilities.wifi) return HOST_ERR_NO_CAPABILITY;
    return cdc::ui::WifiHandlers::instance().acquire() ? HOST_OK : HOST_ERR_TIMEOUT;
}

int prereq_time_synced(const Plugin&, const PrerequisiteSpec&)
{
    auto* rtc = cdc::hal::getRtcInstance();
    return (rtc && rtc->isTimeSet()) ? HOST_OK : HOST_ERR_NOT_FOUND;
}

int prereq_battery_min(const Plugin&, const PrerequisiteSpec& spec)
{
    int min_pct = as_int(spec.params, "min_pct", 0);
    auto* p = cdc::hal::getPowerManagerInstance();
    if (!p) return HOST_ERR_NOT_FOUND;
    return (p->getBatteryPercent() >= min_pct) ? HOST_OK : HOST_ERR_NOT_FOUND;
}

int prereq_usb_connected(const Plugin&, const PrerequisiteSpec&)
{
    auto* p = cdc::hal::getPowerManagerInstance();
    return (p && p->isUsbConnected()) ? HOST_OK : HOST_ERR_NOT_FOUND;
}

int prereq_not_charging(const Plugin&, const PrerequisiteSpec&)
{
    auto* p = cdc::hal::getPowerManagerInstance();
    if (!p) return HOST_ERR_NOT_FOUND;
    auto s = p->getChargeStatus();
    bool charging = (s == cdc::hal::ChargeStatus::FAST_CHARGE) ||
                    (s == cdc::hal::ChargeStatus::PRE_CHARGE);
    return charging ? HOST_ERR_BUSY : HOST_OK;
}

int prereq_min_free_psram(const Plugin&, const PrerequisiteSpec& spec)
{
    int min_kb = as_int(spec.params, "kb", 0);
    size_t free_b = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    return (free_b >= static_cast<size_t>(min_kb) * 1024) ? HOST_OK : HOST_ERR_NO_MEMORY;
}

int prereq_min_free_dram(const Plugin&, const PrerequisiteSpec& spec)
{
    int min_kb = as_int(spec.params, "kb", 0);
    size_t free_b = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    return (free_b >= static_cast<size_t>(min_kb) * 1024) ? HOST_OK : HOST_ERR_NO_MEMORY;
}

int prereq_unlocked(const Plugin&, const PrerequisiteSpec&)
{
    return cdc::core::ModuleRegistry::instance().isLocked() ? HOST_ERR_BUSY : HOST_OK;
}

using PrereqCheck = int (*)(const Plugin&, const PrerequisiteSpec&);

struct PrereqEntry {
    const char* name;
    PrereqCheck check;
};

// Every prerequisite the host knows. A manifest naming another one cannot start.
constexpr PrereqEntry kPrereqs[] = {
    {"wifi_connected", &prereq_wifi_connected},
    {"time_synced",    &prereq_time_synced},
    {"battery_min",    &prereq_battery_min},
    {"usb_connected",  &prereq_usb_connected},
    {"not_charging",   &prereq_not_charging},
    {"min_free_psram", &prereq_min_free_psram},
    {"min_free_dram",  &prereq_min_free_dram},
    {"unlocked",       &prereq_unlocked},
};

PrereqCheck find_check(const std::string& name)
{
    for (const auto& e : kPrereqs) {
        if (name == e.name) return e.check;
    }
    return nullptr;
}

void release_one(const std::string& prereq_name)
{
    if (prereq_name == "wifi_connected") {
        cdc::ui::WifiHandlers::instance().release();
    }
    // Other prerequisites are read-only - no cleanup.
}

}  // namespace

PrereqResult Prerequisites::walk(Plugin& plugin,
                                 std::string& out_failed_name,
                                 std::string& out_on_fail)
{
    const auto& prereqs = plugin.manifest().prerequisites;
    for (size_t i = 0; i < prereqs.size(); ++i) {
        const PrerequisiteSpec& spec = prereqs[i];
        const PrereqCheck check = find_check(spec.name);
        out_failed_name = spec.name;
        out_on_fail     = spec.on_fail.empty() ? "abort" : spec.on_fail;
        if (!check) {
            LOG_E(TAG, "unknown prerequisite '%s' in %s", spec.name.c_str(), plugin.id().c_str());
            return PrereqResult::HardFailed;
        }
        const int rc = check(plugin, spec);
        if (rc == HOST_OK) {
            plugin.acquired_prereqs.push_back(spec.name);
            continue;
        }
        LOG_W(TAG, "prerequisite '%s' failed for %s (rc=%d, on_fail=%s)",
              spec.name.c_str(), plugin.id().c_str(), rc, out_on_fail.c_str());
        if (out_on_fail == "warn") continue;
        if (out_on_fail != "callback") return PrereqResult::HardFailed;
        int32_t cb_rc = 0;
        if (!plugin.callI("plugin_on_prerequisite_failed",
                          {static_cast<int32_t>(i), static_cast<int32_t>(rc)}, &cb_rc)) {
            return PrereqResult::HardFailed;   // export missing or trapped
        }
        if (cb_rc != 0) return PrereqResult::HardFailed;
    }
    out_failed_name.clear();
    out_on_fail.clear();
    return PrereqResult::Ok;
}

void Prerequisites::release(Plugin& plugin)
{
    for (auto it = plugin.acquired_prereqs.rbegin();
         it != plugin.acquired_prereqs.rend(); ++it) {
        release_one(*it);
    }
    plugin.acquired_prereqs.clear();
}

}  // namespace cdc::plugin_manager
