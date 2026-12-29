#include "mod_hsmauth/HsmAuthModule.h"
#include "HsmAuthApplet.h"

#include "cdc_core/Cp437.h"
#include "cdc_core/ModuleRegistry.h"
#include "cdc_log.h"
#include "cdc_scard/applet.h"
#include "cdc_scard/mgmt.h"
#include "cdc_scard/scard_usb.h"
#include "cdc_ui/I18n.h"
#include "cdc_views/ConfirmView.h"
#include "cdc_views/TouchPrompt.h"

#include <cstdio>
#include <esp_timer.h>
#include <iterator>
#include <mutex>

static const char* TAG = "mod_hsmauth";

namespace cdc::mod_hsmauth {

namespace {

constexpr const char* kAppletName = "hsmauth";

constexpr ui::I18nEntry kStrings[] = {
    {"mod_hsmauth.confirm_use",   "Use HSM key %s?"},
    {"mod_hsmauth.confirm_reset", "Reset YubiHSM Auth? Erases all its keys."},
};

ui::TouchConfirm s_touch([]() -> int64_t { return esp_timer_get_time() / 1000; }, [] { return scard_lock_wanted(); });

// Label in the prompt of the command that waits for a confirmation.
std::mutex s_labelMutex;
char s_label[LABEL_MAX + 1];

/// CCID worker: asks the user.
bool confirm(Confirm reason, const char* label) {
    {
        std::lock_guard<std::mutex> lock(s_labelMutex);
        core::cp437::displaySafe(label, s_label, sizeof(s_label));
    }
    return s_touch.confirm(static_cast<uint8_t>(reason), 0, false);
}

ui::ConfirmView::Icon formatPrompt(const ui::TouchConfirm::Request& request, char* out, size_t outLen) {
    if (request.reason == static_cast<uint8_t>(Confirm::RESET)) {
        snprintf(out, outLen, "%s", ui::tr("mod_hsmauth.confirm_reset"));
        return ui::ConfirmView::Icon::WARNING;
    }
    std::lock_guard<std::mutex> lock(s_labelMutex);
    snprintf(out, outLen, ui::tr("mod_hsmauth.confirm_use"), s_label);
    return ui::ConfirmView::Icon::QUESTION;
}

ui::TouchPrompt& touchPrompt() {
    static ui::TouchPrompt prompt(s_touch, formatPrompt);
    return prompt;
}

}  // namespace

HsmAuthModule& HsmAuthModule::instance() {
    static HsmAuthModule inst;
    return inst;
}

bool HsmAuthModule::init() {
    LOG_I(TAG, "Initializing YubiHSM Auth module");
    core::ModuleRegistry::instance().registerModule(this);
    ui::I18n::instance().registerEnglishTable(kStrings, std::size(kStrings));
    static const scard_mgmt_app_t kApp = {kAppletName, "YubiHSM Auth", "mod_hsmauth", SCARD_MGMT_CAP_HSMAUTH, reset};
    scard_mgmt_register_app(&kApp);
    state_ = core::ServiceState::INITIALIZED;
    return true;
}

bool HsmAuthModule::start() {
    if (state_ != core::ServiceState::INITIALIZED && state_ != core::ServiceState::STOPPED) return false;
    usbAcquired_ = scard_usb_acquire();
    if (!usbAcquired_) {
        LOG_W(TAG, "CCID layer unavailable, YubiHSM Auth applet inactive");
    } else if (!scard_register_applet(applet(confirm), false)) {
        core::ModuleRegistry::instance().reportModuleError(getName(), "YubiHSM Auth applet registration failed");
    }
    state_ = core::ServiceState::STARTED;
    return true;
}

void HsmAuthModule::stop() {
    if (usbAcquired_) {
        scard_unregister_applet(kAppletName);
        scard_usb_release();
        usbAcquired_ = false;
    }
    touchPrompt().hide();
    core::ModuleBase::stop();
}

void HsmAuthModule::quiesce() {
    if (usbAcquired_) scard_unregister_applet(kAppletName);
}

void HsmAuthModule::onTick(uint32_t /*nowMs*/) { touchPrompt().tick(); }

}  // namespace cdc::mod_hsmauth

extern "C" void mod_hsmauth_register() {
    cdc::core::ModuleRegistry::instance().registerInitializer(
        []() { cdc::mod_hsmauth::HsmAuthModule::instance().init(); });
}
