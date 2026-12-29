#pragma once

#include <cstdint>

namespace cdc {
namespace hal {
class IDisplay;
class IKeypad;
class IPowerManager;
class ISleepController;
class ISecureElement;
} // namespace hal
} // namespace cdc

namespace cdc::ui {

struct UiDeps {
    hal::IDisplay* display = nullptr;
    hal::IKeypad* keypad = nullptr;
    hal::IPowerManager* power = nullptr;
    hal::ISleepController* sleep = nullptr;
    hal::ISecureElement* secureElement = nullptr;
};

// Initialize UI system (views, menus, callbacks)
void ui_init(const UiDeps& deps);

// Call after modules are initialized to rebuild menus with module items
void ui_on_modules_ready();

// Call once after the plugin system loaded the language overlay; shows the
// boot notices (emptied file volume, secure-element firmware update after a
// power-on reset)
void ui_on_system_ready();

// Rebuild all menus (call after module state changes)
void ui_rebuild_menus();

// Per-loop UI processing (input, timers, rendering)
void ui_process(uint32_t nowMs);

/**
 * \brief Reboots the device into USB download (bootloader) mode.
 *
 * Shows the lock screen with a "BOOTLOADER MODE" text, forces an EPD full
 * refresh, switches off the backlight, then spawns a dedicated task that
 * arms `RTC_CNTL_FORCE_DOWNLOAD_BOOT` and calls `esp_restart()`. Returns to
 * the caller so any locks it holds are released before the reset runs.
 * Asks nothing: the expert menu confirms first, the `BOOTLOADER` shell
 * command needs `AUTH`.
 */
void rebootIntoBootloader();

/**
 * \brief Runs the full wipe on the calling task, then restarts; does not
 *        return. Modules drop unlocked state first, then
 *        core::selfDestruct() removes the wipe markers and erases the secure
 *        element; only then every plugin is unloaded and the modules quiesce
 *        their work for USB hosts (IModule::quiesce), before the secure element
 *        is erased again and NVS, the key store, FAT and core-dump partitions
 *        follow. The main watchdog is paused for the whole wipe.
 */
[[noreturn]] void runFullWipe();

/**
 * \brief Connects the Yubico management applet to the badge. Call once, before
 *        the modules are initialized.
 */
void cardConfigInit();

} // namespace cdc::ui
