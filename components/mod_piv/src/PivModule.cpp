#include "mod_piv/PivModule.h"
#include "piv_defs.h"
#include "piv_keys.h"
#include "piv_objects.h"

#include "cdc_core/ModuleRegistry.h"
#include "cdc_scard/applet.h"
#include "cdc_scard/mgmt.h"
#include "cdc_scard/scard_usb.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_views/ConfirmView.h"
#include "cdc_views/ListView.h"
#include "cdc_views/ToastView.h"
#include "cdc_views/TouchPrompt.h"
#include "cdc_log.h"
#include "serial_cmd/ICommandRegistry.h"
#include "serial_cmd/SubCommand.h"
#include "serial_cmd/Console.h"
#include "serial_cmd/SerialCmd.h"
#include "tropic_slot_map.h"

#include <esp_attr.h>

#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <strings.h>

static const char* TAG = "mod_piv";

namespace cdc::mod_piv {

namespace {

constexpr ui::I18nEntry kStrings[] = {
    {"mod_piv.touch_key",       "Use PIV key %02X?"},
    {"mod_piv.touch_mgmt",      "Allow PIV management key?"},
    {"mod_piv.touch_reset",     "Reset PIV? Erases all PIV keys and certificates."},
    {"mod_piv.touch_title",     "PIV touch"},
    {"mod_piv.no_keys",         "No PIV keys"},
    {"mod_piv.policy_never",    "Off"},
    {"mod_piv.policy_cached",   "Cached"},
    {"mod_piv.policy_always",   "Always"},
    {"mod_piv.policy_strictest","Already the strictest policy"},
    {"mod_piv.pin_title",       "PIV PIN"},
    {"mod_piv.pin_badge",       "Badge PIN, no PUK"},
    {"mod_piv.pin_own",         "Own PIN with PUK"},
    {"mod_piv.pin_confirm_own", "PIV PIN becomes 123456, PUK 12345678. Change both on the computer. Continue?"},
    {"mod_piv.pin_confirm_badge","Delete own PIV PIN and PUK? The badge PIN then opens PIV."},
};

ui::ConfirmView::Icon formatPrompt(const ui::TouchConfirm::Request& request, char* out, size_t outLen) {
    switch (request.reason) {
        case PIV_TOUCH_KEY:
            snprintf(out, outLen, ui::tr("mod_piv.touch_key"), request.keyRef);
            return ui::ConfirmView::Icon::QUESTION;
        case PIV_TOUCH_MGMT:
            snprintf(out, outLen, "%s", ui::tr("mod_piv.touch_mgmt"));
            return ui::ConfirmView::Icon::QUESTION;
        default:
            snprintf(out, outLen, "%s", ui::tr("mod_piv.touch_reset"));
            return ui::ConfirmView::Icon::WARNING;
    }
}

// Touch prompt of the request the CCID worker waits for.
ui::TouchPrompt& touchPrompt() {
    static ui::TouchPrompt prompt(piv_touch(), formatPrompt);
    return prompt;
}

// --- Touch policy menu ---------------------------------------------------------
// Settings > PIV touch: the keys and their touch policy; a policy can only
// become stricter (piv_raise_touch_policy()).

constexpr size_t kKeyCount = PIV_KEY_SLOTS;
// "9A  Always" with a translated policy name.
constexpr size_t kLabelMax = 40;
// Touch policies from loosest to strictest.
constexpr uint8_t kPolicies[] = {PIV_TOUCH_POLICY_NEVER, PIV_TOUCH_POLICY_CACHED,
                                 PIV_TOUCH_POLICY_ALWAYS};
/// Shell names of kPolicies, in the same order.
constexpr const char* kPolicyShellNames[] = {"OFF", "CACHED", "ALWAYS"};
static_assert(std::size(kPolicyShellNames) == std::size(kPolicies));
/// Command group name of the PIV shell command.
constexpr const char* kCmdModule = "piv";
/// Hex digits of a key reference on the shell ("9A").
constexpr size_t kKeyRefDigits = 2;

ui::ListView s_keysView;
ui::ListView s_policyView;
ui::ListItem s_keyItems[kKeyCount];
EXT_RAM_BSS_ATTR char s_keyLabels[kKeyCount][kLabelMax];
ui::ListItem s_policyItems[std::size(kPolicies)];
uint8_t s_selectedKey = 0;
char s_policyTitle[kLabelMax];

const char* policyName(uint8_t policy) {
    switch (policy) {
        case PIV_TOUCH_POLICY_ALWAYS: return ui::tr("mod_piv.policy_always");
        case PIV_TOUCH_POLICY_CACHED: return ui::tr("mod_piv.policy_cached");
        default: return ui::tr("mod_piv.policy_never");
    }
}

struct PolicyQuery {
    uint8_t policies[kKeyCount];
};

// Reads every key's touch policy under the dispatcher lock.
void readPolicies(PolicyQuery* q) {
    scard_run_exclusive([](void* ctx) {
        auto* query = static_cast<PolicyQuery*>(ctx);
        for (size_t i = 0; i < kKeyCount; i++) {
            query->policies[i] = piv_key_touch_policy(pivKeyRef(static_cast<int>(i)));
        }
    }, q);
}

void rebuildKeysView() {
    PolicyQuery q;
    readPolicies(&q);
    uint16_t count = 0;
    for (size_t i = 0; i < kKeyCount; i++) {
        if (q.policies[i] == PIV_TOUCH_POLICY_DEFAULT) continue;
        const uint8_t ref = pivKeyRef(static_cast<int>(i));
        snprintf(s_keyLabels[count], kLabelMax, "%02X  %s", ref, policyName(q.policies[i]));
        s_keyItems[count] = {s_keyLabels[count], 0, false,
                             reinterpret_cast<void*>(static_cast<uintptr_t>(ref))};
        count++;
    }
    s_keysView.preservePosition();
    s_keysView.init(ui::tr("mod_piv.touch_title"), s_keyItems, count);
}

struct RaiseRequest {
    uint8_t keyRef;
    uint8_t policy;
    bool raised;
};

/**
 * \brief Raises the touch policy of a key under the dispatcher lock.
 * \return piv_raise_touch_policy()'s result.
 */
bool raisePolicy(uint8_t keyRef, uint8_t policy) {
    RaiseRequest req = {keyRef, policy, false};
    scard_run_exclusive([](void* ctx) {
        auto* r = static_cast<RaiseRequest*>(ctx);
        r->raised = piv_raise_touch_policy(r->keyRef, r->policy);
    }, &req);
    return req.raised;
}

void onPolicySelect(uint16_t, void* userData) {
    (void)raisePolicy(s_selectedKey, static_cast<uint8_t>(reinterpret_cast<uintptr_t>(userData)));
    ui::ViewStack::instance().pop();
    rebuildKeysView();
    ui::ViewStack::instance().render();
}

void onKeySelect(uint16_t, void* userData) {
    s_selectedKey = static_cast<uint8_t>(reinterpret_cast<uintptr_t>(userData));
    uint8_t current = PIV_TOUCH_POLICY_DEFAULT;
    scard_run_exclusive([](void* ctx) {
        *static_cast<uint8_t*>(ctx) = piv_key_touch_policy(s_selectedKey);
    }, &current);
    uint16_t count = 0;
    for (uint8_t policy : kPolicies) {
        if (!piv_touch_policy_stricter(current, policy)) continue;
        s_policyItems[count++] = {policyName(policy), 0, false,
                                  reinterpret_cast<void*>(static_cast<uintptr_t>(policy))};
    }
    if (count == 0) {
        ui::showToastInfo(ui::tr("mod_piv.policy_strictest"));
        return;
    }
    snprintf(s_policyTitle, sizeof(s_policyTitle), "%02X  %s", s_selectedKey, policyName(current));
    s_policyView.init(s_policyTitle, s_policyItems, count);
    s_policyView.setOnSelect(onPolicySelect);
    ui::ViewStack::instance().push(&s_policyView);
}

ui::IView* keysView() {
    s_keysView.setOnSelect(onKeySelect);
    s_keysView.setEmptyText(ui::tr("mod_piv.no_keys"));
    rebuildKeysView();
    return &s_keysView;
}

// --- PIN menu --------------------------------------------------------------------
// Settings > PIV PIN: the badge PIN, or an own PIN with a PUK as on a YubiKey.
// PIV PIN in the shell does the same behind a confirmation on the badge, so
// only the user of an unlocked badge changes the mode.

ui::ListView s_pinView;
ui::ListItem s_pinItems[2];
/// Row of the own PIN in s_pinItems; the other one is the badge PIN.
constexpr uint16_t kOwnPinRow = 1;

bool ownPinActive() {
    bool active = false;
    scard_run_exclusive([](void* ctx) { *static_cast<bool*>(ctx) = piv_own_pin_active(); }, &active);
    return active;
}

void rebuildPinView() {
    const uint16_t current = ownPinActive() ? kOwnPinRow : 0;
    s_pinItems[0] = {ui::tr("mod_piv.pin_badge")};
    s_pinItems[kOwnPinRow] = {ui::tr("mod_piv.pin_own")};
    s_pinItems[current].icon = '*';
    s_pinView.init(ui::tr("mod_piv.pin_title"), s_pinItems, std::size(s_pinItems));
    s_pinView.setSelection(current);
}

void setOwnPin(bool on) {
    scard_run_exclusive([](void* ctx) { (void)piv_set_own_pin(*static_cast<bool*>(ctx)); }, &on);
    rebuildPinView();
    ui::ViewStack::instance().render();
}

void onPinSelect(uint16_t index, void*) {
    if (index == (ownPinActive() ? kOwnPinRow : 0)) return;
    if (index == kOwnPinRow) {
        ui::showConfirm(ui::tr("mod_piv.pin_confirm_own"), [](void*) { setOwnPin(true); }, nullptr,
                        ui::ConfirmView::Icon::WARNING);
    } else {
        ui::showConfirm(ui::tr("mod_piv.pin_confirm_badge"), [](void*) { setOwnPin(false); }, nullptr,
                        ui::ConfirmView::Icon::WARNING);
    }
}

ui::IView* pinView() {
    s_pinView.setOnSelect(onPinSelect);
    rebuildPinView();
    return &s_pinView;
}

/** \brief Shell name of a touch policy. */
const char* policyShellName(uint8_t policy) {
    for (size_t i = 0; i < std::size(kPolicies); ++i) {
        if (kPolicies[i] == policy) return kPolicyShellNames[i];
    }
    return "?";
}

/**
 * \brief PIV TOUCH [<key> OFF|CACHED|ALWAYS] - lists the touch policy of each
 *        key, or raises one like Settings > PIV touch. Only a stricter policy
 *        is accepted; a PIV reset is the only way back.
 */
void cmdTouch(const char* args) {
    PolicyQuery q;
    readPolicies(&q);
    if (!*args) {
        for (size_t i = 0; i < kKeyCount; i++) {
            if (q.policies[i] == PIV_TOUCH_POLICY_DEFAULT) continue;
            serial::Console::printf("%02X %s\r\n", pivKeyRef(static_cast<int>(i)), policyShellName(q.policies[i]));
        }
        serial::Console::printf("OK\r\n");
        return;
    }
    const char* keyArg = nullptr;
    size_t keyLen = 0;
    const char* policyArg = nullptr;
    serial::parseSubCommand(args, keyArg, keyLen, policyArg);
    char keyHex[kKeyRefDigits + 1] = {};
    char* end = nullptr;
    if (keyLen == kKeyRefDigits) memcpy(keyHex, keyArg, kKeyRefDigits);
    const unsigned long keyRef = std::strtoul(keyHex, &end, 16);
    size_t key = 0;
    while (key < kKeyCount && pivKeyRef(static_cast<int>(key)) != static_cast<int>(keyRef)) ++key;
    size_t policy = 0;
    while (policy < std::size(kPolicies) && strcasecmp(policyArg, kPolicyShellNames[policy]) != 0) ++policy;
    if (keyLen != kKeyRefDigits || *end != '\0' || key == kKeyCount || policy == std::size(kPolicies)) {
        serial::Console::printf("Usage: PIV TOUCH [<key> OFF|CACHED|ALWAYS], key in hex as PIV TOUCH lists it\r\n");
        return;
    }
    const uint8_t current = q.policies[key];
    if (current == PIV_TOUCH_POLICY_DEFAULT) {
        serial::Console::printf("ERROR: No PIV key %02lX\r\n", keyRef);
        return;
    }
    if (!piv_touch_policy_stricter(current, kPolicies[policy])) {
        serial::Console::printf("ERROR: Key %02lX is %s; only a stricter policy can be set\r\n", keyRef,
                                policyShellName(current));
        return;
    }
    if (!raisePolicy(static_cast<uint8_t>(keyRef), kPolicies[policy])) {
        serial::Console::printf("ERROR: Failed to store the policy\r\n");
        return;
    }
    serial::Console::printf("OK: Key %02lX %s\r\n", keyRef, kPolicyShellNames[policy]);
}

/** \brief Switches the PIN mode for the shell and prints the mode in effect. */
template <bool On>
void switchPinMode() {
    bool ok = On;
    scard_run_exclusive([](void* ctx) {
        bool* value = static_cast<bool*>(ctx);
        *value = piv_set_own_pin(*value);
    }, &ok);
    serial::Console::printf(ok ? "OK: %s\r\n" : "ERROR: Not changed, the PIV PIN is %s\r\n",
                            ownPinActive() ? "OWN" : "BADGE");
}

/**
 * \brief PIV PIN [BADGE|OWN] - prints which PIN opens PIV, or switches it like
 *        Settings > PIV PIN after a confirmation on the badge.
 */
void cmdPin(const char* args) {
    const bool own = strcasecmp(args, "OWN") == 0;
    if (!*args) {
        serial::Console::printf("OK: %s\r\n", ownPinActive() ? "OWN" : "BADGE");
    } else if (!own && strcasecmp(args, "BADGE") != 0) {
        serial::Console::printf("Usage: PIV PIN [BADGE|OWN]\r\n");
    } else if (own == ownPinActive()) {
        serial::Console::printf("OK: %s\r\n", own ? "OWN" : "BADGE");
    } else if (own) {
        serial::SerialCmd::confirmOnBadge(ui::tr("mod_piv.pin_confirm_own"), switchPinMode<true>);
    } else {
        serial::SerialCmd::confirmOnBadge(ui::tr("mod_piv.pin_confirm_badge"), switchPinMode<false>);
    }
}

const serial::SubCommand kPivSubs[] = {
    {"TOUCH", "[<key> OFF|CACHED|ALWAYS]", "List or raise the touch policy of a key", cmdTouch},
    {"PIN", "[BADGE|OWN]", "Show or choose the PIN that opens PIV (asks on the badge)", cmdPin},
    {nullptr, nullptr, nullptr, nullptr},
};

void cmdPiv(const char* args) { serial::dispatchSubCommand("PIV", args, kPivSubs); }

} // namespace

PivModule& PivModule::instance() {
    static PivModule inst;
    return inst;
}

bool PivModule::init() {
    LOG_I(TAG, "Initializing PIV module");
    core::ModuleRegistry::instance().registerModule(this);
    ui::I18n::instance().registerEnglishTable(kStrings, std::size(kStrings));
    static const scard_mgmt_app_t kApp = {"piv", "PIV", "mod_piv", SCARD_MGMT_CAP_PIV, piv_reset};
    scard_mgmt_register_app(&kApp);

    if (!slotRange_.hasEcc || !slotRange_.hasRmem) {
        core::ModuleRegistry::instance().reportModuleError(getName(), "PIV slot range missing");
        state_ = core::ServiceState::ERROR;
        return false;
    }
    if (!piv_init(slotRange_)) {
        core::ModuleRegistry::instance().reportModuleError(getName(), "PIV backend init failed");
        state_ = core::ServiceState::ERROR;
        return false;
    }
    core::ModuleRegistry::instance().clearModuleErrorByName(getName());
    state_ = core::ServiceState::INITIALIZED;
    return true;
}

bool PivModule::start() {
    if (state_ != core::ServiceState::INITIALIZED && state_ != core::ServiceState::STOPPED) {
        return false;
    }
    // The applet is registered whenever the CCID layer runs; it is reachable
    // once the interface is in the USB descriptor. When the CCID layer cannot
    // start, the module still starts and the applet stays unregistered until
    // the module starts again.
    usbAcquired_ = scard_usb_acquire();
    if (!usbAcquired_) {
        LOG_W(TAG, "CCID layer unavailable, PIV applet inactive");
    } else if (!scard_register_applet(piv_applet(), false)) {
        core::ModuleRegistry::instance().reportModuleError(getName(), "PIV applet registration failed");
    }
    if (!serial::getCommandRegistry().registerCommand(
            {"PIV", "PIV card: TOUCH/PIN", cmdPiv, kCmdModule, true, kPivSubs})) {
        LOG_W(TAG, "PIV command not registered");
    }
    state_ = core::ServiceState::STARTED;
    return true;
}

void PivModule::stop() {
    serial::getCommandRegistry().unregisterModule(kCmdModule);
    if (usbAcquired_) {
        scard_unregister_applet("piv");
        scard_usb_release();
        usbAcquired_ = false;
    }
    touchPrompt().hide();
    core::ModuleBase::stop();
}

/**
 * \brief Waits for a PIV APDU in progress and keeps the applet from running
 *        again.
 */
void PivModule::quiesce() {
    if (usbAcquired_) scard_unregister_applet("piv");
}

void PivModule::onTick(uint32_t /*nowMs*/) {
    touchPrompt().tick();
}

void PivModule::onLock() { piv_touch().forgetTouch(); }

uint8_t PivModule::getMenuItems(core::ModuleMenuItem* items, uint8_t maxItems) {
    if (!items || maxItems == 0) return 0;
    items[0] = {ui::tr("mod_piv.touch_title"), 58, keysView, nullptr, getName(),
                core::MenuLocation::SETTINGS_MENU, nullptr, "settings.piv"};
    if (maxItems < 2) return 1;
    items[1] = {ui::tr("mod_piv.pin_title"), 59, pinView, nullptr, getName(),
                core::MenuLocation::SETTINGS_MENU, nullptr, "settings.piv_pin"};
    return 2;
}

core::IModule::SlotRequest PivModule::getSlotRequest() const {
    core::IModule::SlotRequest req = {};
    req.mapName = getName();
    req.minEccSlots = 3;   // 9A, 9C, 9E
    req.minRmemSlots = 2 + PIV_RETIRED_KEY_COUNT;  // piv_state, 9D key, retired keys
    return req;
}

void PivModule::setSlotRange(const core::IModule::SlotRange& range) {
    slotRange_ = range;
}

} // namespace cdc::mod_piv

extern "C" void mod_piv_register() {
    cdc::core::ModuleRegistry::instance().registerInitializer([]() {
        cdc::mod_piv::PivModule::instance().init();
    });
}
