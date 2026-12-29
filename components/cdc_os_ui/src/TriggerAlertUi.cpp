/**
 * \file TriggerAlertUi.cpp
 * \brief Alert of the locked badge for an event of a plugin trigger: Y leads to
 *        the PIN entry, after which the plugin starts, N drops the event.
 */

#include "AppUiInternal.h"
#include "cdc_core/Cp437.h"
#include "cdc_hal/IDisplay.h"
#include "cdc_os_ui/FeedbackPresenter.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_views/ConfirmView.h"
#include "plugin_manager/PluginManager.h"
#include "plugin_manager/PluginTrigger.h"

#include <cstdio>
#include <string>

namespace cdc::ui {

namespace {

using plugin_manager::PluginTrigger;

constexpr uint8_t  ALERT_BLINKS = 1;
constexpr uint16_t ALERT_BLINK_HALF_MS = 250;
/// Bytes of the plugin name in the alert, terminator included.
constexpr size_t PLUGIN_NAME_SIZE = 32;

ConfirmView s_alert;
/// Trigger of the shown alert, nullptr while none is shown.
PluginTrigger* s_alertTrigger = nullptr;
/// Last event the frontlight blinked for.
const PluginTrigger* s_blinkTrigger = nullptr;
uint32_t s_blinkEvent = 0;

void onUnlock(void*) {
    s_alertTrigger = nullptr;
    // The unlocked badge starts the plugin (PluginManager::processMainTask()).
    requestUnlockForTransfer(nullptr, nullptr);
}

void onDismiss(void*) {
    if (s_alertTrigger) s_alertTrigger->discard();
    s_alertTrigger = nullptr;
}

/** \brief The alert text: never content or type of a received code. */
std::string alertText(PluginTrigger& trigger) {
    const std::string ask = std::string("\n") + ui::tr("core.trigger_unlock");
    if (!trigger.alertNamesPlugin()) return ui::tr(trigger.waitingKey()) + ask;
    char name[PLUGIN_NAME_SIZE];
    const std::string id = trigger.pendingStart();
    core::cp437::displaySafe(plugin_manager::PluginManager::instance().displayName(id).c_str(), name, sizeof(name));
    return name + ask;
}

void show(PluginTrigger& trigger) {
    s_alert.init(alertText(trigger).c_str(), ConfirmView::Icon::NONE);
    s_alert.setHintKey("core.hint_trigger_alert");
    s_alert.setOnConfirm(onUnlock);
    s_alert.setOnCancel(onDismiss);
    if (!s_alert.showPrompt()) return;
    s_alertTrigger = &trigger;
    const uint32_t event = trigger.eventNumber();
    if (s_blinkTrigger == &trigger && s_blinkEvent == event) return;
    s_blinkTrigger = &trigger;
    s_blinkEvent = event;
    hal::winkBacklight(ALERT_BLINKS, ALERT_BLINK_HALF_MS);
}

}  // namespace

void triggerAlertProcess() {
    auto& stack = ViewStack::instance();
    if (s_alertTrigger) {
        if (isBadgeLocked() && s_alertTrigger->pending() && stack.isModalShown(&s_alert)) return;
        stack.removeModal(&s_alert);
        s_alertTrigger = nullptr;
    }
    if (!isBadgeLocked() || stack.depth() != 1 || !noticeScreenFree()) return;
    for (PluginTrigger* trigger : PluginTrigger::all()) {
        if (!trigger->pending()) continue;
        show(*trigger);
        return;
    }
}

}  // namespace cdc::ui
