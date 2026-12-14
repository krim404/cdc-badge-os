/**
 * \file host_api_alarm.cpp
 * \brief Plugin alarms: the host_alarm_* API on top of the firmware alarm
 *        service, limited to the alarms the calling plugin owns.
 */

#include "plugin_manager/host_api.h"
#include "plugin_manager/Plugin.h"
#include "cdc_os_ui/AlarmService.h"
#include "cdc_core/Raii.h"
#include "host_str_conv.h"

#include <cstring>

extern "C" void* plg_get_active_plugin(void);

using cdc::ui::AlarmEntry;
using cdc::ui::AlarmSchedule;
using cdc::ui::AlarmService;
using cdc::ui::AlarmTime;

static_assert(HOST_ALARM_LABEL_MAX == cdc::ui::ALARM_LABEL_MAX, "label limit differs");
static_assert(HOST_ALARM_LABEL_BYTES == HOST_ALARM_LABEL_MAX * 3 + 1, "label buffer too small");
static_assert(HOST_ALARM_MAX == AlarmSchedule::CAPACITY, "alarm pool size differs");
static_assert(HOST_ALARM_DAYS_ALL == cdc::ui::ALARM_DAYS_DAILY, "weekday mask differs");

namespace {

/** \brief Id of the calling plugin, nullptr without the alarm capability. */
const char* callerId()
{
    auto* p = static_cast<cdc::plugin_manager::Plugin*>(plg_get_active_plugin());
    return (p && p->manifest().capabilities.alarm) ? p->id().c_str() : nullptr;
}

int32_t addAlarm(const AlarmTime& t, const char* label)
{
    const char* owner = callerId();
    if (!owner) return HOST_ERR_NO_CAPABILITY;
    auto& service = AlarmService::instance();
    if (!service.isClockSet()) return HOST_ERR_BUSY;
    if (!service.isValid(t)) return HOST_ERR_INVALID_ARG;
    const uint32_t id = service.add(owner, t, label);
    return id != 0 ? static_cast<int32_t>(id) : HOST_ERR_NO_MEMORY;
}

}  // namespace

extern "C" {

int32_t host_alarm_add_once(int64_t unix_time, const char* label)
{
    AlarmTime t;
    t.onceAt = unix_time;
    return addAlarm(t, label);
}

int32_t host_alarm_add_repeat(uint8_t hour, uint8_t minute, uint8_t day_mask, const char* label)
{
    // An empty day mask reads as a one-shot alarm without a time: invalid.
    AlarmTime t;
    t.hour = hour;
    t.minute = minute;
    t.days = day_mask;
    return addAlarm(t, label);
}

int host_alarm_remove(uint32_t id)
{
    const char* owner = callerId();
    if (!owner) return HOST_ERR_NO_CAPABILITY;
    return AlarmService::instance().remove(owner, id) ? HOST_OK : HOST_ERR_NOT_FOUND;
}

int host_alarm_clear(void)
{
    const char* owner = callerId();
    if (!owner) return HOST_ERR_NO_CAPABILITY;
    AlarmService::instance().removeOwner(owner);
    return HOST_OK;
}

int host_alarm_list(host_alarm_t* out, size_t* count)
{
    const char* owner = callerId();
    if (!owner) return HOST_ERR_NO_CAPABILITY;
    if (!out || !count) return HOST_ERR_INVALID_ARG;

    auto& service = AlarmService::instance();
    const uint8_t cap = *count < HOST_ALARM_MAX ? static_cast<uint8_t>(*count) : HOST_ALARM_MAX;
    const auto entries = cdc::core::psramAlloc<AlarmEntry>(cap);
    if (cap != 0 && !entries) return HOST_ERR_NO_MEMORY;
    const uint8_t n = service.list(entries.get(), cap, owner);
    for (uint8_t i = 0; i < n; ++i) {
        const AlarmEntry& e = entries[i];
        host_alarm_t& a = out[i];
        a = host_alarm_t{};
        a.unix_time = e.time.days == cdc::ui::ALARM_DAYS_ONCE ? e.time.onceAt : 0;
        a.id = e.id;
        service.localTime(e, a.hour, a.minute);
        a.day_mask = e.time.days;
        a.enabled = e.enabled ? 1 : 0;
        cdc::plugin_manager::copyUtf8(e.label, a.label, sizeof(a.label));
    }
    *count = n;
    return HOST_OK;
}

}  // extern "C"
