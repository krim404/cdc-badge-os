#pragma once

/**
 * Internal header shared between AppUi sub-files.
 * Not part of the public API - only used by AppUi*.cpp and *MenuUi.cpp files.
 */

#include "cdc_ui/ViewStack.h"
#include "cdc_ui/I18n.h"
#include "cdc_views/ListView.h"
#include "cdc_views/ToastView.h"
#include "cdc_views/InfoView.h"
#include "cdc_views/ConfirmView.h"
#include "cdc_views/T9InputView.h"
#include "cdc_core/ModuleRegistry.h"
#include "cdc_core/EventBus.h"

#include <cstdint>
#include <goodisplay/gdey029T94.h>
#include <Fonts/FreeMonoBold9pt7b.h>

namespace cdc::ui {

// ============================================================================
// Shared Constants
// ============================================================================

static constexpr uint32_t TOAST_DURATION_SHORT_MS = 1000;
static constexpr uint32_t TOAST_DURATION_MEDIUM_MS = 1500;
static constexpr uint32_t TOAST_DURATION_LONG_MS = 2500;

// ============================================================================
// Shared Drawing Helpers
// ============================================================================

/**
 * Draw RSSI signal strength bars (used by WiFi and BLE scan views)
 */
void drawSignalBars(Gdey029T94* gfx, int x, int y, int8_t rssi, bool inverted);

// ============================================================================
// Module-backed Menus
// ============================================================================

/**
 * \brief Opens a module menu entry: pushes its view, or runs its onSelect
 *        action when it has no view.
 */
void openModuleMenuItem(const core::ModuleMenuItem& item);

/**
 * \brief List menu of fixed entries around the entries modules register for
 *        one menu location: the top entries, the entries of the started
 *        modules sorted by priority, then the bottom entries.
 */
class ModuleMenu {
public:
    /// One fixed entry: i18n label key, action run on select, optional status icon getter.
    struct Entry {
        const char* labelKey;
        void (*action)();
        uint8_t (*icon)() = nullptr;
    };

    /// The entry tables must outlive the menu; top and bottom together stay below MAX_ITEMS.
    ModuleMenu(const char* titleKey, core::MenuLocation location,
               const Entry* top, uint8_t topCount,
               const Entry* bottom = nullptr, uint8_t bottomCount = 0);

    /// Builds the entries afresh and opens the menu at its first entry.
    void show();

    /// Rebuilds labels, icons and module entries in place, keeping the selection.
    void rebuild();

private:
    static constexpr uint8_t MAX_ITEMS = 16;

    static void onSelect(uint16_t index, void* userData);
    void build();
    void select(uint16_t index);

    const char* titleKey_;
    core::MenuLocation location_;
    const Entry* top_;
    uint8_t topCount_;
    const Entry* bottom_;
    uint8_t bottomCount_;
    ListView view_;
    ListItem items_[MAX_ITEMS];
    core::ModuleMenuItem moduleItems_[MAX_ITEMS];
    uint8_t moduleCount_ = 0;
};

// ============================================================================
// Cross-file Menu Rebuild Functions
// ============================================================================

// Called by feature files when they need to trigger menu rebuilds
void rebuildMainMenu();

/// \brief True while the badge is locked, also with a PIN entry open over the lock screen.
bool isBadgeLocked();

/**
 * \brief Wake the screen and run the PIN-unlock flow for a transfer accepted on
 *        the lock screen, then invoke `onUnlocked(userData)` on success.
 *
 * Lets a feature surface its own request prompt over the lock screen and, once
 * the user accepts, gate the action behind the badge PIN (mirrors FIDO2). The
 * callback runs only after a successful unlock; cancel/lockout keeps the badge
 * locked and never calls it.
 */
void requestUnlockForTransfer(void (*onUnlocked)(void*), void* userData);

// ============================================================================
// Feature Sub-file Entry Points
// ============================================================================

// WiFi (WifiMenuUi.cpp)
void showWifiMainMenu();
void rebuildWifiMainMenu();

// Bluetooth (BluetoothMenuUi.cpp)
void showBluetoothMenu();
void rebuildBluetoothMenu();

// Message transfer (MsgTransferUi.cpp)
void msgTransferUiInit();
void msgTransferUiProcess(uint32_t nowMs);
bool msgTransferUiRejectConsent();  // rejects the consent prompt if it is the top modal
void showBeaconMenu();     // complete beacon flow (toggle, name, scan) under Bluetooth
void showMsgBeaconScan();   // read-only beacon scan of the beacon menu

// Expert & Modules (ExpertMenuUi.cpp)
void showExpertMenu();
void showModulesView();
void onModuleErrorEvent(const core::Event& evt);

/**
 * \brief Switches a module on (persistently enabled and started) or off
 *        (persistently disabled and stopped), reports a failed start or a
 *        needed USB replug and rebuilds the menus.
 * \param index Module index in the ModuleRegistry.
 * \param on Wanted state.
 */
void setModuleRunning(uint8_t index, bool on);

// USB services (UsbServicesUi.cpp)
void showUsbServicesMenu();

// Alarms (AlarmMenuUi.cpp)
void showAlarmMenu();
void registerAlarmSerialCommand();

// Backup (BackupMenuUi.cpp)
void showBackupMenu();
void registerBackupSerialCommand();

// Duress / self-destruct PIN setup (AppUi.cpp, owns the PinChangeView instance)
void showDuressPinSetup();

/**
 * \brief Forces the badge into a quiet state ahead of the bootloader reset:
 *        pops every view back to the lock screen, replaces the lock-screen
 *        text with "BOOTLOADER MODE" and how to resume (RESET button or
 *        esptool) and triggers a full EPD refresh + backlight off.
 *
 * Provided by AppUi.cpp because it touches the static lock-screen instance.
 */
void prepareForBootloaderReset();

} // namespace cdc::ui
