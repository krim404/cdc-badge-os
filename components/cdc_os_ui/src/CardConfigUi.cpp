/**
 * \file
 * \brief Badge side of the Yubico management applet (cdc_scard/mgmt.h) and of
 *        the Security Domain (cdc_scard/security_domain.h): asks the user
 *        before a host changes or resets the USB applications or SCP keys,
 *        carries out what runs on the main task, and offers the
 *        application switches under Settings > USB > USB Services.
 */

#include "AppUiInternal.h"
#include "cdc_os_ui/AppUi.h"
#include "cdc_core/ModuleRegistry.h"
#include "cdc_core/UsbServiceManager.h"
#include "cdc_scard/applet.h"
#include "cdc_scard/mgmt.h"
#include "cdc_scard/security_domain.h"
#include "cdc_views/TouchPrompt.h"
#include "cdc_log.h"
#include "esp_timer.h"
#include "usb_badge/usb_cdc.h"

#include <cstdio>
#include <cstring>
#include <mutex>
#include <utility>

static const char* TAG = "CARD_CFG";

namespace cdc::ui {

namespace {

/// Time between a confirmed request and its execution: the response reaches the
/// host before the USB connection is interrupted.
constexpr uint32_t kApplyDelayMs = 500;
/// Room for the labels of every application.
constexpr size_t kNamesMax = 96;

/// Prompts of the touch confirmation.
enum Prompt : uint8_t { PROMPT_CONFIG, PROMPT_RESET, PROMPT_RESET_FINAL, PROMPT_SCP_KEYS, PROMPT_SCP_RESET };

TouchConfirm s_touch([]() -> int64_t { return esp_timer_get_time() / 1000; }, [] { return scard_lock_wanted(); });
/// The change PROMPT_CONFIG shows; written by the worker before it asks.
scard_mgmt_change_t s_change = {};

/// Confirmed work for the main task.
struct Pending {
    bool waiting = false;
    bool timed = false;  ///< dueMs is set.
    uint32_t dueMs = 0;
    uint16_t capsOn = 0;
    uint16_t capsOff = 0;
    bool reenumerate = false;
};
std::mutex s_pendingMutex;
Pending s_pending;

/// Writes the labels of the applications with one of `caps`, comma separated.
void appNames(uint16_t caps, char* out, size_t outLen) {
    out[0] = '\0';
    for (size_t i = 0; const scard_mgmt_app_t* app = scard_mgmt_app_at(i); ++i) {
        if ((caps & app->caps) == 0) continue;
        const size_t used = strlen(out);
        snprintf(out + used, outLen - used, "%s%s", used ? ", " : "", app->label);
    }
}

/// Appends "\n<text>" with the names of `caps` filled into its %s.
void appendCaps(char* out, size_t outLen, const char* key, uint16_t caps) {
    if (caps == 0) return;
    char names[kNamesMax];
    appNames(caps, names, sizeof(names));
    const size_t used = strlen(out);
    if (used + 1 >= outLen) return;
    out[used] = '\n';
    snprintf(out + used + 1, outLen - used - 1, tr(key), names);
}

ConfirmView::Icon formatPrompt(const TouchConfirm::Request& request, char* out, size_t outLen) {
    if (request.reason == PROMPT_RESET) {
        char names[kNamesMax];
        appNames(UINT16_MAX, names, sizeof(names));
        snprintf(out, outLen, tr("core.cardcfg_reset"), names);
        return ConfirmView::Icon::WARNING;
    }
    if (request.reason == PROMPT_RESET_FINAL) {
        snprintf(out, outLen, "%s", tr("core.cardcfg_reset_sure"));
        return ConfirmView::Icon::WARNING;
    }
    if (request.reason == PROMPT_SCP_KEYS || request.reason == PROMPT_SCP_RESET) {
        const bool reset = request.reason == PROMPT_SCP_RESET;
        snprintf(out, outLen, "%s", tr(reset ? "core.cardcfg_scp_reset" : "core.cardcfg_scp_keys"));
        return reset ? ConfirmView::Icon::WARNING : ConfirmView::Icon::QUESTION;
    }
    snprintf(out, outLen, "%s", tr("core.cardcfg_ask"));
    appendCaps(out, outLen, "core.cardcfg_on", s_change.caps_on);
    appendCaps(out, outLen, "core.cardcfg_off", s_change.caps_off);
    if (s_change.lock != SCARD_MGMT_LOCK_UNCHANGED) {
        const size_t used = strlen(out);
        snprintf(out + used, outLen - used, "\n%s",
                 tr(s_change.lock == SCARD_MGMT_LOCK_SET ? "core.cardcfg_lock" : "core.cardcfg_unlock"));
    }
    return ConfirmView::Icon::QUESTION;
}

TouchPrompt& prompt() {
    static TouchPrompt instance(s_touch, formatPrompt);
    return instance;
}

/// CCID worker: asks the user. The badge itself has to be unlocked, also in the
/// USB keep-unlocked mode.
bool confirmChange(const scard_mgmt_change_t* change) {
    const auto& modules = core::ModuleRegistry::instance();
    if (modules.isLocked()) return false;
    s_change = *change;
    const bool confirmed = change->device_reset
                               ? s_touch.confirm(PROMPT_RESET, 0, false) &&
                                     s_touch.confirm(PROMPT_RESET_FINAL, 0, false)
                               : s_touch.confirm(PROMPT_CONFIG, 0, false);
    return confirmed && !modules.isLocked();
}

/// CCID worker: asks the user about the SCP keys, on an unlocked badge as confirmChange().
bool confirmKeys(scard_sd_confirm_t what) {
    const auto& modules = core::ModuleRegistry::instance();
    return !modules.isLocked() && s_touch.confirm(what == SCARD_SD_RESET ? PROMPT_SCP_RESET : PROMPT_SCP_KEYS, 0, false) &&
           !modules.isLocked();
}

/// CCID worker: queues the change for the main task; a later one overrides an earlier.
void queueChange(uint16_t capsOn, uint16_t capsOff, bool reenumerate) {
    std::lock_guard<std::mutex> lock(s_pendingMutex);
    s_pending.capsOn = static_cast<uint16_t>((s_pending.capsOn & ~capsOff) | capsOn);
    s_pending.capsOff = static_cast<uint16_t>((s_pending.capsOff & ~capsOn) | capsOff);
    s_pending.reenumerate |= reenumerate;
    s_pending.waiting = true;
    s_pending.timed = false;
}

/// Starts or stops a module that is not in the wanted state. True when it was switched.
bool switchModule(const char* name, bool on) {
    auto& modules = core::ModuleRegistry::instance();
    const int index = modules.findModuleIndex(name);
    if (index < 0) return false;
    const core::IModule* module = modules.getModuleAt(static_cast<uint8_t>(index));
    if ((module->getState() == core::ServiceState::STARTED) == on) return false;
    setModuleRunning(static_cast<uint8_t>(index), on);
    return true;
}

void applyChange(const Pending& work) {
    LOG_I(TAG, "Host changed the USB applications: on 0x%03x, off 0x%03x", work.capsOn, work.capsOff);
    bool switched = false;
    for (size_t i = 0; const scard_mgmt_app_t* app = scard_mgmt_app_at(i); ++i) {
        // An applet is switched off in the dispatcher; its module keeps running.
        if (work.capsOn & app->caps) {
            switched |= switchModule(app->module, true);
        } else if (!app->applet && (work.capsOff & app->caps)) {
            switched |= switchModule(app->module, false);
        }
    }
    if (work.reenumerate && !switched) usb_cdc_reenumerate();
}

// Callbacks of the USB service rows, one set per application index.
template <size_t I>
bool enableApp() { return scard_mgmt_set_app_enabled(scard_mgmt_app_at(I)->caps, true); }

template <size_t I>
void disableApp() { (void)scard_mgmt_set_app_enabled(scard_mgmt_app_at(I)->caps, false); }

template <size_t I>
core::UsbServiceState appState() {
    using core::UsbServiceState;
    const scard_mgmt_app_t& app = *scard_mgmt_app_at(I);
    if (!scard_mgmt_app_enabled(app.caps)) return UsbServiceState::Off;
    const core::IModule* module = core::ModuleRegistry::instance().getModule(app.module);
    return module && module->getState() == core::ServiceState::STARTED ? UsbServiceState::On
                                                                       : UsbServiceState::Unavailable;
}

template <size_t I>
void registerRow() {
    const scard_mgmt_app_t* app = scard_mgmt_app_at(I);
    if (!app || !app->applet) return;
    core::UsbServiceDesc desc = {};
    desc.id = app->applet;
    desc.label = app->label;
    desc.enable = enableApp<I>;
    desc.disable = disableApp<I>;
    desc.getState = appState<I>;
    desc.ownsState = true;
    if (!core::UsbServiceManager::instance().registerService(desc)) {
        LOG_E(TAG, "USB service %s not registered", desc.id);
    }
}

template <size_t... I>
void registerRows(std::index_sequence<I...>) { (registerRow<I>(), ...); }

} // namespace

void cardConfigInit() {
    static constexpr scard_mgmt_host_t kHost = {confirmChange, queueChange};
    scard_mgmt_init(&kHost);
    scard_sd_init(confirmKeys);
}

void cardConfigModulesReady() { registerRows(std::make_index_sequence<SCARD_MGMT_MAX_APPS>()); }

void cardConfigProcess(uint32_t nowMs) {
    prompt().tick();
    Pending work;
    {
        std::lock_guard<std::mutex> lock(s_pendingMutex);
        if (!s_pending.waiting) return;
        if (!s_pending.timed) {
            s_pending.timed = true;
            s_pending.dueMs = nowMs + kApplyDelayMs;
        }
        if (static_cast<int32_t>(nowMs - s_pending.dueMs) < 0) return;
        work = s_pending;
        s_pending = {};
    }
    applyChange(work);
}

} // namespace cdc::ui
