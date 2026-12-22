/**
 * \file
 * \brief BLE keyboard module: driver registration and the menu and shell
 *        command of the layout of external keyboards.
 */

#include "mod_blekbd/BleKeyboardModule.h"
#include "mod_blekbd/BleKeyboardDriver.h"

#include "cdc_bleclient/BleClientManager.h"
#include "cdc_core/ModuleRegistry.h"
#include "cdc_os_ui/KeyboardLayoutUi.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/LayoutSetting.h"
#include "cdc_log.h"
#include "serial_cmd/ICommandRegistry.h"
#include "serial_cmd/SubCommand.h"

#include <iterator>

namespace cdc::mod_blekbd {

namespace {

const char* TAG = "BleKbdMod";
/// Sort order among the Bluetooth menu entries of modules.
constexpr uint8_t kMenuPriority = 56;
/// Command group name of the BLEKBD shell command.
constexpr const char* kCmdModule = "blekbd";

constexpr ui::I18nEntry kStrings[] = {
    {"mod_blekbd.class",        "Keyboard"},
    {"mod_blekbd.layout_menu",  "External keyboard layout"},
    {"mod_blekbd.ready_boot",   "Ready (boot)"},
    {"mod_blekbd.ready_report", "Ready (report)"},
    {"mod_blekbd.setting_up",   "Setting up"},
    {"mod_blekbd.unsupported",  "Not supported"},
};

/// \brief BLEKBD LAYOUT [AUTO|US|<code>]: the layout of external keyboards, like the layout menu.
void cmdLayout(const char* args) { ui::keyboardLayoutCommand(ui::LayoutSetting::external(), "BLEKBD", args); }

const serial::SubCommand kBleKbdSubs[] = {
    {"LAYOUT", ui::LAYOUT_COMMAND_ARGS, "Show or set the layout of external keyboards", cmdLayout},
    {nullptr, nullptr, nullptr, nullptr},
};

void cmdBleKbd(const char* args) { serial::dispatchSubCommand("BLEKBD", args, kBleKbdSubs); }

void openLayoutMenu() {
    ui::openKeyboardLayoutMenu(ui::LayoutSetting::external(), ui::tr("mod_blekbd.layout_menu"));
}

}  // namespace

BleKeyboardModule& BleKeyboardModule::instance() {
    static BleKeyboardModule inst;
    return inst;
}

bool BleKeyboardModule::init() {
    ui::I18n::instance().registerEnglishTable(kStrings, std::size(kStrings));
    core::ModuleRegistry::instance().registerModule(this);
    state_ = core::ServiceState::INITIALIZED;
    return true;
}

bool BleKeyboardModule::start() {
    if (state_ != core::ServiceState::INITIALIZED && state_ != core::ServiceState::STOPPED) {
        return false;
    }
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

uint8_t BleKeyboardModule::getMenuItems(core::ModuleMenuItem* items, uint8_t maxItems) {
    if (!items || maxItems == 0) return 0;
    items[0] = {ui::tr("mod_blekbd.layout_menu"), kMenuPriority, nullptr, nullptr, "mod_blekbd",
                core::MenuLocation::BLUETOOTH_MENU, openLayoutMenu, "bt.keyboard_layout"};
    return 1;
}

}  // namespace cdc::mod_blekbd

extern "C" void mod_blekbd_register() {
    cdc::core::ModuleRegistry::instance().registerInitializer([]() {
        cdc::mod_blekbd::BleKeyboardModule::instance().init();
    });
}
