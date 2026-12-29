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
#include "cdc_os_ui/MenuActions.h"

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
 * RSSI range of a signal bar display in dBm: `full` and stronger shows all
 * bars, `empty` and weaker shows one bar, the bars in between split the range
 * evenly.
 */
struct SignalRange {
    int8_t full;
    int8_t empty;
};

/// WiFi access points.
constexpr SignalRange WIFI_SIGNAL_RANGE{-49, -79};
/// BLE devices and badge beacons; two badges side by side read about -58 dBm.
constexpr SignalRange BLE_SIGNAL_RANGE{-62, -92};

constexpr int SIGNAL_BARS_MAX = 4;

/** \brief Number of filled bars (1 to SIGNAL_BARS_MAX) for \p rssi in \p range. */
constexpr int signalBars(int8_t rssi, SignalRange range) {
    if (rssi >= range.full) return SIGNAL_BARS_MAX;
    if (rssi <= range.empty) return 1;
    return 1 + (SIGNAL_BARS_MAX - 1) * (rssi - range.empty) / (range.full - range.empty);
}

static_assert(signalBars(-49, WIFI_SIGNAL_RANGE) == 4 && signalBars(-50, WIFI_SIGNAL_RANGE) == 3 &&
              signalBars(-60, WIFI_SIGNAL_RANGE) == 2 && signalBars(-70, WIFI_SIGNAL_RANGE) == 1 &&
              signalBars(-58, BLE_SIGNAL_RANGE) == 4, "signal bar thresholds");

/**
 * Draw RSSI signal strength bars for \p rssi in \p range (used by WiFi and BLE
 * scan views)
 */
void drawSignalBars(Gdey029T94* gfx, int x, int y, int8_t rssi, bool inverted, SignalRange range);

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
 *        modules sorted by priority, then the bottom entries. The fixed
 *        entries are registered menu actions.
 */
class ModuleMenu {
public:
    /// One fixed entry: a menu action with its id, label, action and optional status glyph.
    using Entry = MenuAction;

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
    MenuActionTable topActions_;
    MenuActionTable bottomActions_;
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
 * locked and never calls it. `onUnlocked` may be nullptr.
 */
void requestUnlockForTransfer(void (*onUnlocked)(void*), void* userData);

// ============================================================================
// Feature Sub-file Entry Points
// ============================================================================

// WiFi (WifiMenuUi.cpp)
void showWifiMainMenu();
void rebuildWifiMainMenu();
/// \brief Syncs the clock over NTP on a connection of requestWifiConnection(), with result toasts.
void syncTimeOverWifi();
/// \brief Main-loop step: answers a connection request whose setup flow was left and opens
///        the setup flow a failed WifiHandlers::acquire() asked for.
void wifiMenuProcess(uint32_t nowMs);

// Bluetooth (BluetoothMenuUi.cpp)
void showBluetoothMenu();
void rebuildBluetoothMenu();
/// \brief Opens the list of a finished device scan (main loop).
void bluetoothMenuProcess(uint32_t nowMs);
/// \brief Registers the AUTH-gated BLE serial command; false if the registry refused it.
bool registerBluetoothSerialCommand();

// BLE client devices (BleClientMenuUi.cpp)
/// \brief Scans for devices a client driver handles and lists them for pairing.
void showBleClientConnect();
/// \brief Lists the paired client devices with connect, disconnect and forget.
void showBleClientDevices();
/// \brief Opens the candidate list of a finished client scan (main loop).
void bleClientMenuProcess(uint32_t nowMs);

// Message transfer (MsgTransferUi.cpp)
void msgTransferUiInit();
void msgTransferUiProcess(uint32_t nowMs);

/**
 * \brief Shows, keeps or removes the alert of the locked badge that a plugin
 *        waits for the unlock (PluginTrigger). Main task, once per UI pass.
 */
void triggerAlertProcess();
bool msgTransferUiRejectConsent();  // rejects the consent prompt if it is the top modal
void showBeaconMenu();     // complete beacon flow (send and search toggles, name, scan) under Bluetooth
void showMsgBeaconScan();   // read-only beacon scan of the beacon menu
/// \brief Registers the AUTH-gated BEACON serial command; false if the registry refused it.
bool registerBeaconSerialCommand();

// Expert & Modules (ExpertMenuUi.cpp)
void showExpertMenu();
void showModulesView();
void onModuleErrorEvent(const core::Event& evt);

/**
 * \brief Switches a module on (persistently enabled and started) or off
 *        (persistently disabled and stopped), reports a failed start or a
 *        needed USB replug and rebuilds the menus. A module that carries
 *        a Bluetooth link of the speech output stays on.
 * \param index Module index in the ModuleRegistry.
 * \param on Wanted state.
 */
void setModuleRunning(uint8_t index, bool on);

/**
 * \brief Registers the switches of the card applications as USB services, once
 *        the modules have registered their applications.
 */
void cardConfigModulesReady();

/**
 * \brief Main task, every tick: shows the prompt of the management applet and
 *        carries out confirmed requests once their response is sent.
 */
void cardConfigProcess(uint32_t nowMs);

// USB services (UsbServicesUi.cpp)
/// \brief Opens Settings > USB services.
void showUsbServicesMenu();
/// \brief Opens the USB services list with a closing continue row (onboarding).
void showUsbServicesSetup();

// Alarms (AlarmMenuUi.cpp)
void showAlarmMenu();
void registerAlarmSerialCommand();

// Backup (BackupMenuUi.cpp)
void showBackupMenu();

/** \brief Wipes a backup passphrase that waits for its second entry. */
void wipeBackupPassphrase();
void registerBackupSerialCommand();

// Main menu and Settings (AppUi.cpp)
/// \brief The main menu list.
ListView* mainMenuView();
/// \brief Opens Settings.
void showSettingsMenu();
/// \brief Opens the language picker of Settings > Language with \p hint as its
///        footer (nullptr for the default hint).
void showLanguageMenu(const char* hint);
/// \brief Opens Settings > Timezone: the offset slider, then on save the
///        daylight saving question.
void showTimezoneSlider();
/// \brief Opens Settings > Set Date at the current local date.
void showDateInput();
/// \brief Opens Settings > Set Time at the current local time.
void showTimeInput();

// First-start onboarding (OnboardingUi.cpp)
/**
 * \brief Pushes the onboarding with its "Start setup?" prompt.
 * \param recordOffer Whether answering the prompt stores the offered flag.
 */
void startOnboarding(bool recordOffer);
/// \brief Whether the onboarding was offered on this badge (NVS flag).
bool onboardingOffered();

/** \brief Whether the onboarding shows its language step. */
bool onboardingInLanguageStep();

/**
 * \brief Pushes the onboarding again at the step after the language step;
 *        for a run that the language change closed with every other view.
 */
void resumeOnboardingAfterLanguage();

// Favorites (FavoritesUi.cpp)
/// \brief Opens Settings > Favorites at the first slot.
void showFavoritesEditor();
/// \brief Registers the AUTH-gated FAV serial command; false if the registry refused it.
bool registerFavoritesSerialCommand();
/// \brief Opens Settings > Favorites at \p slot.
void showFavoritesEditorSlot(uint8_t slot);
/// \brief Opens the main menu, Settings and Settings > Favorites at \p slot
///        over the unlocked screen.
void showFavoritesEditorFromUnlocked(uint8_t slot);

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
