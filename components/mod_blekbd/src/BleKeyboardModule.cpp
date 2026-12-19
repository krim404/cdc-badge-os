/**
 * \file
 * \brief BLE keyboard module: driver registration and the layout setting.
 */

#include "mod_blekbd/BleKeyboardModule.h"
#include "mod_blekbd/BleKeyboardDriver.h"

#include "cdc_bleclient/BleClientManager.h"
#include "cdc_core/ModuleRegistry.h"
#include "cdc_core/Raii.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_views/ListView.h"
#include "cdc_views/ToastView.h"
#include "cdc_log.h"
#include "serial_cmd/ICommandRegistry.h"
#include "serial_cmd/SubCommand.h"
#include "serial_cmd/Console.h"
#include "nvs.h"

#include <iterator>
#include <strings.h>

namespace cdc::mod_blekbd {

namespace {

const char* TAG = "BleKbdMod";
constexpr const char* kNvsNamespace = "mod_blekbd";
constexpr const char* kNvsKeyLayout = "layout";
/// UI language whose keyboards default to the German layout.
constexpr const char* kGermanLanguage = "de";
/// Sort order among the Bluetooth menu entries of modules.
constexpr uint8_t kMenuPriority = 56;
/// Command group name of the BLEKBD shell command.
constexpr const char* kCmdModule = "blekbd";

using Choice = BleKeyboardDriver::LayoutChoice;

constexpr ui::I18nEntry kStrings[] = {
    {"mod_blekbd.class",        "Keyboard"},
    {"mod_blekbd.layout_menu",  "Keyboard layout"},
    {"mod_blekbd.layout_auto",  "Auto (language)"},
    {"mod_blekbd.layout_us",    "US"},
    {"mod_blekbd.layout_de",    "German"},
    {"mod_blekbd.ready_boot",   "Ready (boot)"},
    {"mod_blekbd.ready_report", "Ready (report)"},
    {"mod_blekbd.setting_up",   "Setting up"},
    {"mod_blekbd.unsupported",  "Not supported"},
};

Choice s_choice = Choice::AUTO;
ui::ListView s_layoutMenu;
ui::ListItem s_layoutItems[3];

KeyLayout resolve(Choice choice) {
    switch (choice) {
        case Choice::US: return KeyLayout::US;
        case Choice::DE: return KeyLayout::DE;
        default:
            return ui::I18n::instance().getLanguageCode() == kGermanLanguage ? KeyLayout::DE
                                                                              : KeyLayout::US;
    }
}

void loadChoice() {
    core::NvsScope nvs(kNvsNamespace, NVS_READONLY);
    uint8_t v = static_cast<uint8_t>(Choice::AUTO);
    if (nvs && nvs_get_u8(nvs, kNvsKeyLayout, &v) == ESP_OK && v <= static_cast<uint8_t>(Choice::DE)) {
        s_choice = static_cast<Choice>(v);
    }
}

bool storeChoice(Choice choice) {
    core::NvsScope nvs(kNvsNamespace, NVS_READWRITE);
    if (!nvs) return false;
    if (nvs_set_u8(nvs, kNvsKeyLayout, static_cast<uint8_t>(choice)) != ESP_OK) return false;
    return nvs.commit() == ESP_OK;
}

/**
 * \brief Stores and applies a layout choice.
 * \return false if it could not be stored; the choice in effect stays.
 */
bool applyChoice(Choice choice) {
    if (!storeChoice(choice)) return false;
    s_choice = choice;
    BleKeyboardDriver::instance().setLayout(resolve(s_choice));
    return true;
}

void onLayoutSelect(uint16_t index, void* userData) {
    (void)userData;
    if (index > static_cast<uint8_t>(Choice::DE)) return;
    if (!applyChoice(static_cast<Choice>(index))) {
        ui::showToastError(ui::tr("core.failed"));
        return;
    }
    ui::showToastSuccess(ui::tr("core.ok"));
    ui::ViewStack::instance().pop();
}

/// Shell names of the layout choices, indexed by Choice.
constexpr const char* kChoiceNames[] = {"AUTO", "US", "DE"};

/**
 * \brief BLEKBD LAYOUT [AUTO|US|DE] - prints the layout choice, or stores and
 *        applies one like the layout menu. AUTO follows the UI language.
 */
void cmdLayout(const char* args) {
    if (!*args) {
        serial::Console::printf("%s\r\n", kChoiceNames[static_cast<uint8_t>(s_choice)]);
        return;
    }
    for (size_t i = 0; i < std::size(kChoiceNames); ++i) {
        if (strcasecmp(args, kChoiceNames[i]) != 0) continue;
        if (!applyChoice(static_cast<Choice>(i))) {
            serial::Console::printf("ERROR: Failed to store the layout\r\n");
            return;
        }
        serial::Console::printf("OK: Layout %s\r\n", kChoiceNames[i]);
        return;
    }
    serial::Console::printf("Usage: BLEKBD LAYOUT [AUTO|US|DE]\r\n");
}

const serial::SubCommand kBleKbdSubs[] = {
    {"LAYOUT", "[AUTO|US|DE]", "Show or set the layout of BLE keyboards", cmdLayout},
    {nullptr, nullptr, nullptr, nullptr},
};

void cmdBleKbd(const char* args) { serial::dispatchSubCommand("BLEKBD", args, kBleKbdSubs); }

ui::IView* layoutMenu() {
    s_layoutItems[0] = {ui::tr("mod_blekbd.layout_auto"), 0, false, nullptr};
    s_layoutItems[1] = {ui::tr("mod_blekbd.layout_us"), 0, false, nullptr};
    s_layoutItems[2] = {ui::tr("mod_blekbd.layout_de"), 0, false, nullptr};
    s_layoutItems[static_cast<uint8_t>(s_choice)].icon = '*';
    s_layoutMenu.setOnSelect(onLayoutSelect);
    s_layoutMenu.init(ui::tr("mod_blekbd.layout_menu"), s_layoutItems, std::size(s_layoutItems));
    return &s_layoutMenu;
}

}  // namespace

BleKeyboardModule& BleKeyboardModule::instance() {
    static BleKeyboardModule inst;
    return inst;
}

bool BleKeyboardModule::init() {
    ui::I18n::instance().registerEnglishTable(kStrings, std::size(kStrings));
    loadChoice();
    core::ModuleRegistry::instance().registerModule(this);
    state_ = core::ServiceState::INITIALIZED;
    return true;
}

bool BleKeyboardModule::start() {
    if (state_ != core::ServiceState::INITIALIZED && state_ != core::ServiceState::STOPPED) {
        return false;
    }
    BleKeyboardDriver::instance().setLayout(resolve(s_choice));
    if (!bleclient::BleClientManager::instance().registerDriver(&BleKeyboardDriver::instance())) {
        LOG_E(TAG, "Keyboard driver not registered");
        return false;
    }
    if (!serial::getCommandRegistry().registerCommand(
            {"BLEKBD", "BLE keyboards: LAYOUT", cmdBleKbd, kCmdModule, true, kBleKbdSubs})) {
        LOG_W(TAG, "BLEKBD command not registered");
    }
    state_ = core::ServiceState::STARTED;
    return true;
}

void BleKeyboardModule::stop() {
    serial::getCommandRegistry().unregisterModule(kCmdModule);
    bleclient::BleClientManager::instance().unregisterDriver(&BleKeyboardDriver::instance());
    state_ = core::ServiceState::STOPPED;
}

void BleKeyboardModule::onTick(uint32_t nowMs) {
    (void)nowMs;
    // AUTO follows a language change.
    BleKeyboardDriver::instance().setLayout(resolve(s_choice));
}

uint8_t BleKeyboardModule::getMenuItems(core::ModuleMenuItem* items, uint8_t maxItems) {
    if (!items || maxItems == 0) return 0;
    items[0] = {ui::tr("mod_blekbd.layout_menu"), kMenuPriority, layoutMenu, nullptr, "mod_blekbd",
                core::MenuLocation::BLUETOOTH_MENU, nullptr, "bt.keyboard_layout"};
    return 1;
}

}  // namespace cdc::mod_blekbd

extern "C" void mod_blekbd_register() {
    cdc::core::ModuleRegistry::instance().registerInitializer([]() {
        cdc::mod_blekbd::BleKeyboardModule::instance().init();
    });
}
