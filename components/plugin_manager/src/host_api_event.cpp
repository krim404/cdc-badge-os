/**
 * \file host_api_event.cpp
 * \brief EventBus subscribe/unsubscribe/publish for plugins.
 *
 * Subscriptions are bound to the plugin instance that registered them
 * (foreground or background). When an event matches, the host dispatches
 * plugin_on_action(action_id, evt_type, evt_value) to the owning plugin
 * regardless of who currently has the UI focus. Only the owner can cancel a
 * subscription, only the public EVENT_* bits can be subscribed, and unloading
 * the plugin drops all its subscriptions.
 */

#include "cdc_core/EventBus.h"
#include "cdc_hal/IKeypad.h"
#include "plugin_manager/host_api.h"
#include "plugin_manager/Plugin.h"
#include "plugin_manager/PluginManager.h"
#include "plugin_manager/PluginUiState.h"
#include "plugin_manager/SlotTable.h"

extern "C" void* plg_get_active_plugin(void);
extern "C" void  plg_log_warn(const char* msg);

namespace {

// The public EVENT_* bits (host_api.h) MUST equal 1u << the matching core
// EventType ordinal, because on_bus_event matches subscriptions with
// `1u << evt.type`. cdc::core::EventType is the single source of truth; these
// asserts fail the build if the enum is ever reordered out from under the
// public constants (instead of silently breaking plugin subscriptions).
static_assert(EVENT_KEY_PRESSED       == cdc::core::EventBus::eventMask(cdc::core::EventType::KEY_PRESSED), "EVENT_* drift");
static_assert(EVENT_KEY_RELEASED      == cdc::core::EventBus::eventMask(cdc::core::EventType::KEY_RELEASED), "EVENT_* drift");
static_assert(EVENT_KEY_LONG_PRESS    == cdc::core::EventBus::eventMask(cdc::core::EventType::KEY_LONG_PRESS), "EVENT_* drift");
static_assert(EVENT_POWER_USB_CONN    == cdc::core::EventBus::eventMask(cdc::core::EventType::POWER_USB_CONNECTED), "EVENT_* drift");
static_assert(EVENT_POWER_USB_DISCONN == cdc::core::EventBus::eventMask(cdc::core::EventType::POWER_USB_DISCONNECTED), "EVENT_* drift");
static_assert(EVENT_POWER_CHARGING    == cdc::core::EventBus::eventMask(cdc::core::EventType::POWER_CHARGING), "EVENT_* drift");
static_assert(EVENT_POWER_BATT_LOW    == cdc::core::EventBus::eventMask(cdc::core::EventType::POWER_BATTERY_LOW), "EVENT_* drift");
static_assert(EVENT_POWER_BATT_CRIT   == cdc::core::EventBus::eventMask(cdc::core::EventType::POWER_BATTERY_CRITICAL), "EVENT_* drift");
static_assert(EVENT_SYSTEM_UNLOCK     == cdc::core::EventBus::eventMask(cdc::core::EventType::SYSTEM_UNLOCK), "EVENT_* drift");
static_assert(EVENT_SYSTEM_LOCK       == cdc::core::EventBus::eventMask(cdc::core::EventType::SYSTEM_LOCK), "EVENT_* drift");
static_assert(EVENT_SYSTEM_SLEEP      == cdc::core::EventBus::eventMask(cdc::core::EventType::SYSTEM_SLEEP), "EVENT_* drift");
static_assert(EVENT_SYSTEM_WAKE       == cdc::core::EventBus::eventMask(cdc::core::EventType::SYSTEM_WAKE), "EVENT_* drift");
static_assert(EVENT_BLE_CONNECTED     == cdc::core::EventBus::eventMask(cdc::core::EventType::BLE_CONNECTED), "EVENT_* drift");
static_assert(EVENT_BLE_DISCONNECTED  == cdc::core::EventBus::eventMask(cdc::core::EventType::BLE_DISCONNECTED), "EVENT_* drift");
static_assert(EVENT_TIMER_TICK        == cdc::core::EventBus::eventMask(cdc::core::EventType::TIMER_TICK), "EVENT_* drift");
static_assert(EVENT_MODULE_EVENT      == cdc::core::EventBus::eventMask(cdc::core::EventType::MODULE_EVENT), "EVENT_* drift");
static_assert(EVENT_DISPLAY_REFRESH   == cdc::core::EventBus::eventMask(cdc::core::EventType::DISPLAY_REFRESH), "EVENT_* drift");
static_assert(EVENT_FRAMES_DONE       == cdc::core::EventBus::eventMask(cdc::core::EventType::FRAMES_DONE), "EVENT_* drift");

// Every public EVENT_* bit; the other event types are internal to the firmware.
constexpr uint32_t kPublicEventMask =
    EVENT_KEY_PRESSED | EVENT_KEY_RELEASED | EVENT_KEY_LONG_PRESS |
    EVENT_POWER_USB_CONN | EVENT_POWER_USB_DISCONN | EVENT_POWER_CHARGING |
    EVENT_POWER_BATT_LOW | EVENT_POWER_BATT_CRIT | EVENT_SYSTEM_UNLOCK |
    EVENT_SYSTEM_LOCK | EVENT_SYSTEM_SLEEP | EVENT_SYSTEM_WAKE |
    EVENT_BLE_CONNECTED | EVENT_BLE_DISCONNECTED | EVENT_TIMER_TICK |
    EVENT_MODULE_EVENT | EVENT_DISPLAY_REFRESH | EVENT_FRAMES_DONE;

struct PluginSubscription {
    void*    plugin     = nullptr;
    uint32_t action_id  = 0;
    uint32_t mask       = 0;
    uint8_t  bus_id     = 0;
    bool     used       = false;
};

constexpr size_t MAX_PLUGIN_SUBSCRIPTIONS = 16;
cdc::plugin_manager::SlotTable<PluginSubscription, MAX_PLUGIN_SUBSCRIPTIONS> s_subs{};

// on_bus_event is registered with the core EventBus exactly once (plg_event_init);
// the per-plugin fan-out happens in on_bus_event, so plugin subscriptions never
// consume more than one slot of the small core handler table.
bool    s_core_subscribed = false;
uint8_t s_core_bus_id     = 0;

PluginSubscription* slotForId(uint32_t id) {
    return s_subs.lookup(static_cast<int>(id));
}

// Keep the keypad in deferred short-press mode whenever any plugin is
// subscribed to KEY_LONG_PRESS, so a held key yields only the long-press and
// not the tap. Recomputed from the table on every subscribe/unsubscribe.
void update_long_press_defer() {
    constexpr uint32_t kLongPressBit =
        1u << static_cast<uint8_t>(cdc::core::EventType::KEY_LONG_PRESS);
    bool wanted = false;
    for (auto& s : s_subs.slots) {
        if (s.used && (s.mask & kLongPressBit)) {
            wanted = true;
            break;
        }
    }
    if (auto* kp = cdc::hal::getKeypadInstance()) {
        kp->setDeferShortPress(cdc::hal::IKeypad::DEFER_SRC_EVENT, wanted);
    }
}

// Key events carry what the user types (including the lock-screen PIN), so
// they reach only the foreground plugin while one of its views has focus.
bool is_key_event(cdc::core::EventType type) {
    return type == cdc::core::EventType::KEY_PRESSED ||
           type == cdc::core::EventType::KEY_RELEASED ||
           type == cdc::core::EventType::KEY_LONG_PRESS;
}

// True if subscription `s` receives an event of `type`. A frame sequence
// plays on the foreground plugin's canvas, so its end reaches only that plugin.
bool delivers(const PluginSubscription& s, cdc::core::EventType type) {
    if (!s.used || (s.mask & (1u << static_cast<uint8_t>(type))) == 0) return false;
    if (type == cdc::core::EventType::FRAMES_DONE) {
        return cdc::plugin_manager::PluginManager::instance().isForeground(
            static_cast<const cdc::plugin_manager::Plugin*>(s.plugin));
    }
    return !is_key_event(type) ||
           cdc::plugin_manager::PluginUiState::instance().hasInputFocus(s.plugin);
}

void on_bus_event(const cdc::core::Event& evt) {
    if (evt.type == cdc::core::EventType::KEY_PRESSED) {
        cdc::plugin_manager::PluginUiState::instance().queueButton(evt.data.value);
    }
    bool matched = false;
    for (auto& s : s_subs.slots) {
        if (!delivers(s, evt.type)) continue;
        matched = true;
        cdc::plugin_manager::PluginManager::instance().dispatchActionTo(
            static_cast<cdc::plugin_manager::Plugin*>(s.plugin),
            s.action_id,
            static_cast<uint32_t>(evt.type),
            evt.data.value);
    }
    if (matched) {
        cdc::plugin_manager::PluginManager::instance().dispatchEventAll(
            static_cast<uint32_t>(evt.type), evt.data.value);
    }
}

}  // namespace

extern "C" {

int host_event_subscribe(uint32_t event_mask, uint32_t action_id)
{
    auto* plugin = plg_get_active_plugin();
    if (!plugin) return HOST_ERR_NO_CAPABILITY;
    event_mask &= kPublicEventMask;
    if (event_mask == 0) return HOST_ERR_INVALID_ARG;

    int slot_id = 0;
    PluginSubscription* slot = s_subs.allocate(slot_id);
    if (!slot) {
        plg_log_warn("EventBus: plugin subscription table full");
        return HOST_ERR_NO_MEMORY;
    }

    slot->plugin    = plugin;
    slot->action_id = action_id;
    slot->mask      = event_mask;
    slot->used      = true;
    slot->bus_id    = s_core_bus_id;

    update_long_press_defer();
    return slot_id;
}

int host_event_unsubscribe(uint32_t subscription_id)
{
    auto* slot = slotForId(subscription_id);
    if (!slot || slot->plugin != plg_get_active_plugin()) return HOST_ERR_NOT_FOUND;
    // The shared core subscription stays registered for the process lifetime;
    // only the per-plugin fan-out slot is released here.
    *slot = PluginSubscription{};
    update_long_press_defer();
    return HOST_OK;
}

/// Register the plugin fan-out with the core EventBus. Called once by
/// PluginManager::init; key presses reach plugin_on_button through it even
/// without any subscription.
void plg_event_init(void)
{
    if (s_core_subscribed) return;
    s_core_bus_id = cdc::core::EventBus::instance().subscribe(on_bus_event, 0xFFFFFFFFu);
    s_core_subscribed = true;
}

/// True if `plugin` has a subscription that receives an event of `event_type`.
bool plg_event_subscribed(const void* plugin, uint32_t event_type)
{
    const auto type = static_cast<cdc::core::EventType>(event_type);
    for (const auto& s : s_subs.slots) {
        if (s.plugin == plugin && delivers(s, type)) return true;
    }
    return false;
}

/// Drop every subscription of a plugin that is being unloaded.
void plg_event_on_unload(void* plugin)
{
    bool dropped = false;
    for (auto& s : s_subs.slots) {
        if (s.used && s.plugin == plugin) {
            s = PluginSubscription{};
            dropped = true;
        }
    }
    if (dropped) update_long_press_defer();
}

int host_event_publish(uint32_t module_event_subtype, uint32_t value)
{
    constexpr unsigned kSubtypeBits = 8;
    constexpr uint32_t kSubtypeMax  = (1u << kSubtypeBits) - 1;
    constexpr uint32_t kValueMax    = UINT32_MAX >> kSubtypeBits;
    if (module_event_subtype > kSubtypeMax || value > kValueMax) return HOST_ERR_INVALID_ARG;
    if (!cdc::core::EventBus::instance().publish(cdc::core::EventType::MODULE_EVENT,
                                                 module_event_subtype | (value << kSubtypeBits))) {
        return HOST_ERR_BUSY;
    }
    return HOST_OK;
}

}  // extern "C"
