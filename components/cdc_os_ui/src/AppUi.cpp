/**
 * \file
 * \brief Core App UI setup including lock flow, menus, and status icon updates.
 *
 * Feature-specific menu logic lives in dedicated compilation units:
 * - WifiMenuUi.cpp
 * - BluetoothMenuUi.cpp
 * - ExpertMenuUi.cpp
 */

#include "AppUiInternal.h"
#include "cdc_ui/LanguageCode.h"
#include "cdc_ui/LayoutSetting.h"
#include "cdc_os_ui/AppUi.h"
#include "cdc_os_ui/views/LockScreenView.h"
#include "cdc_os_ui/views/UnlockedView.h"
#include "cdc_os_ui/views/PinChangeView.h"
#include "cdc_os_ui/views/BlePairingPromptView.h"
#include "cdc_os_ui/WifiHandlers.h"
#include "cdc_os_ui/SettingsHandlers.h"
#include "cdc_os_ui/SleepManager.h"
#include "cdc_os_ui/AlarmService.h"
#include "cdc_os_ui/FeedbackPresenter.h"
#include "cdc_os_ui/HardwareInfo.h"
#include "cdc_os_ui/FavoritesStore.h"
#include "cdc_os_ui/Onboarding.h"
#include "cdc_core/PinManager.h"
#include "cdc_core/BatteryPolicy.h"
#include "cdc_core/FactoryReset.h"
#include "cdc_core/HostOperation.h"
#include "cdc_core/MainWatchdog.h"
#include "cdc_core/feature_flags.h"
#include "cdc_core/TropicSlotMap.h"
#include "cdc_core/TropicStorage.h"
#include "cdc_core/UsbManager.h"
#include "cdc_core/UsbKeepUnlocked.h"
#include "cdc_core/Raii.h"

#include "cdc_views/SliderView.h"
#include "cdc_views/PinEntryView.h"
#include "cdc_views/DateInputView.h"
#include "cdc_views/TimeInputView.h"
#include "cdc_views/FrameSequencer.h"
#include "plugin_manager/LanguageDownloadView.h"
#include "plugin_manager/PluginListView.h"
#include "plugin_manager/PluginManager.h"
#include "plugin_manager/PluginStorage.h"
#include "cdc_msg/MessageTransfer.h"
#include "cdc_bleclient/BleClientManager.h"
#include "cdc_ui/KeyboardInput.h"
#include "cdc_ui/ListNav.h"
#include "cdc_ui/A11yAnnouncer.h"
#include "cdc_ui/TextCapture.h"
#include "Adafruit_GFX.h"

#include "cdc_hal/IDisplay.h"
#include "cdc_hal/IKeypad.h"
#include "cdc_hal/IPowerManager.h"
#include "cdc_hal/ISleepController.h"
#include "cdc_hal/ISecureElement.h"
#include "cdc_hal/IWifiController.h"
#include "cdc_hal/IBluetoothController.h"
#include "cdc_hal/IRtc.h"

#include "serial_cmd/SerialCmd.h"
#include "cdc_log.h"
#include "usb_badge/usb_cdc.h"
#include "esp_attr.h"
#include "nvs.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <iterator>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_system.h"
#include "esp_timer.h"

static const char* TAG = "AppUi";

namespace cdc::ui {

/** \brief Menu sizing and inactivity timeout constants. */

static constexpr uint8_t MAIN_MENU_MAX_ITEMS = 16;
// Fixed main-menu entries appended after the dynamic module items; the
// trailing MAIN_MENU_FIXED_COUNT is their number, derived automatically.
enum MainMenuFixed : uint8_t { MM_PLUGINS, MM_ALARMS, MM_TOOLS, MM_SETTINGS, MAIN_MENU_FIXED_COUNT };

static constexpr uint32_t INACTIVITY_TIMEOUT_MS = 5 * 60 * 1000;

/// Upper bound on languages shown in the picker (English + overlay files).
static constexpr uint16_t MAX_LANGUAGES = 16;

/** \brief Static UI state and lazily constructed view pointers. */
static LockScreenView* s_lockScreen = nullptr;
static UnlockedView* s_unlockedView = nullptr;
static PinEntryView* s_pinEntry = nullptr;
static ListView* s_mainMenu = nullptr;
static SliderView* s_brightnessSlider = nullptr;
static SliderView* s_sleepSlider = nullptr;
static SliderView* s_usbUnlockLimitSlider = nullptr;
static SliderView* s_timezoneSlider = nullptr;
static ListView* s_languageMenu = nullptr;
static DateInputView* s_dateInput = nullptr;
static TimeInputView* s_timeInput = nullptr;
static PinChangeView* s_pinChangeView = nullptr;
static PinChangeView* s_duressPinView = nullptr;
static PinChangeView* s_pinSetupView = nullptr;
static BlePairingPromptView* s_pairingPrompt = nullptr;
static cdc::plugin_manager::PluginListView* s_pluginListView = nullptr;

// A pairing request (numeric comparison or passkey entry) arrives on the
// nimble_host task; the prompt must be shown from the main/UI task. The request
// is parked here under a mutex and the UI work is deferred via
// BLE_PAIRING_REQUEST.
struct PendingPairing {
    bool     valid = false;
    uint16_t connHandle = 0xFFFF;
    uint32_t passkey = 0;
    bool     passkeyEntry = false;
};
static PendingPairing s_pendingPairing;
static SemaphoreHandle_t s_blePendingMutex = nullptr;

/// Callback invoked once after a successful PIN unlock that was started for a
/// pending BLE transfer (numeric-comparison pairing or transfer consent accepted
/// on the lock screen). Cleared by a plain unlock so it never fires unexpectedly.
static void (*s_transferUnlockCb)(void*) = nullptr;
static void* s_transferUnlockUd = nullptr;
/// Pairing shown on the lock screen; answered with its handle and code once the
/// unlock PIN succeeds, if it still waits then.
static PendingPairing s_lockedPairing;

/** \brief Runtime dependencies provided during `ui_init`. */
static UiDeps s_deps = {};

/** \brief Main-menu backing storage for module and fixed menu entries. */
static ListItem s_mainMenuItems[MAIN_MENU_MAX_ITEMS];
static core::ModuleMenuItem s_mainMenuModuleItems[MAIN_MENU_MAX_ITEMS];
static uint8_t s_mainMenuPluginCount = 0;

/** \brief Language menu backing storage (filled dynamically from overlay files),
 *         with the "Download languages" row after the languages. */
static ListItem s_languageItems[MAX_LANGUAGES + 1];
static char     s_languageCodes[MAX_LANGUAGES][ui::kMaxLanguageCodeLen + 1];
/// Own copies: a language rescan invalidates the names of I18n.
EXT_RAM_BSS_ATTR static char s_languageNames[MAX_LANGUAGES][I18n::MAX_LANG_NAME_BYTES];
static uint16_t s_languageCount = 0;

/** \brief Last rendered minute for lock-screen clock throttling. */
static int8_t s_lastMinute = -1;

/** \brief Last known status-icon inputs to avoid redundant updates. */
static bool s_lastUsbConnected = false;
static bool s_lastCharging = false;
static bool s_lastWifiConnected = false;
static bool s_lastBleEnabled = false;
static bool s_lastBackgroundPlugin = false;
static bool s_lastBatteryPresent = false;
static bool s_lastUsbKeepUnlocked = false;
static bool s_lastKeyLocked = false;
static bool s_lastUsbData = false;
static bool s_lastBeacon = false;

// Throttle for the battery-percent ADC sample on the lockscreen. The BQ25895
// ADC step is 20 mV, mapped over 1000 mV (3200-4200 mV) the linear curve gives
// ~2 %/step; an unrestricted per-tick sample makes ADC jitter flip the
// rendered percentage, marking the view dirty and triggering a partial EPD
// refresh on essentially every tick.
static constexpr uint32_t BATTERY_SAMPLE_INTERVAL_MS = 30000;
static uint32_t s_lastBatterySampleMs = 0;

/** \brief Battery policy state, its last sample time and the level acted on. */
static core::BatteryPolicy s_batteryPolicy;
static uint32_t s_lastPolicySampleMs = 0;
static core::BatteryLevel s_batteryActedLevel = core::BatteryLevel::NORMAL;

/** \brief Display time of the battery-low notice. */
static constexpr uint16_t BATTERY_LOW_NOTICE_MS = 5000;

/** \brief Plugin unload attempts before a full wipe; each waits up to 1 s for a running call. */
static constexpr uint8_t WIPE_PLUGIN_UNLOAD_ATTEMPTS = 5;

/** \brief Charging state last published as POWER_CHARGING. */
static bool s_chargingPublished = false;

/** \brief Period of the TIMER_TICK event and the uptime of the last one. */
static constexpr uint32_t TIMER_TICK_PERIOD_MS = 1000;
static uint32_t s_lastTimerTickMs = 0;

// Set from the keypad task when the N+Y rescue chord is held; consumed by
// ui_process on the UI task, which performs the anti-block instant lock.
static std::atomic<bool> s_antiBlockLockRequested{false};

// True while the inactivity timeout returns to the lock screen. Every other
// lock of an unlocked badge is a manual lock and ends the USB keep-unlocked mode.
static bool s_inactivityLockActive = false;

// Set while the inactivity auto-lock waits for the host request that ran when
// it fell due at s_autoLockDueMs (core::HostOperation).
static bool s_autoLockDue = false;
static uint32_t s_autoLockDueMs = 0;

/** \brief Returns effective main-menu item count including fixed entries. */
static inline uint8_t getMainMenuCount() { return s_mainMenuPluginCount + MAIN_MENU_FIXED_COUNT; }

/** \brief Starts unlock flow from lock screen. */
static void onUnlockRequested();

/** \brief Lock-screen accept of a BLE pairing: drives PIN unlock, then pairs. */
static void onBlePairingLockedAccept(void* userData);
/** \brief Answers the lock-screen-accepted pairing once the unlock PIN succeeds. */
static void onBlePairingUnlocked(void* userData);
/** \brief Verifies entered PIN via PinManager. */
static bool onPinVerify(const char* pin);
/** \brief Handles successful unlock and transitions to the unlocked screen. */
static void onPinSuccess();
/** \brief Unlocks like onPinSuccess and starts the USB keep-unlocked mode. */
static void onPinSuccessKeepUsbUnlocked();
/** \brief Handles main-menu item selection. */
static void onMainMenuSelect(uint16_t index, void* userData);
/** \brief Handles language-menu item selection. */
static void onLanguageSelect(uint16_t index, void* userData);
static void onLanguageMenuKey(uint16_t index, void* userData);
/** \brief Rebuilds the language picker from the overlay files present. */
static void rebuildLanguageMenu();
/** \brief Rebuilds labels for translatable menus after language change. */
static void rebuildMenuLabels();
/** \brief Callback invoked when inactivity timeout is reached. */
static void onInactivityTimeout();

/**
 * \brief Draws RSSI signal bars using the shared lock-screen visual style.
 * \param gfx Display graphics context.
 * \param x Left position.
 * \param y Top reference position.
 * \param rssi Signal strength in dBm.
 * \param inverted Whether to draw inverted colors.
 * \param range RSSI range of full and of one bar.
 */
void drawSignalBars(Gdey029T94* gfx, int x, int y, int8_t rssi, bool inverted, SignalRange range) {
    if (!gfx) return;

    const int bars = signalBars(rssi, range);

    uint16_t fg = inverted ? EPD_WHITE : EPD_BLACK;

    int barWidth = 3;
    int gap = 1;
    int baseY = y + 13;

    for (int i = 0; i < SIGNAL_BARS_MAX; i++) {
        int barHeight = 4 + i * 3;
        int bx = x + i * (barWidth + gap);
        int by = baseY - barHeight;

        if (i < bars) {
            gfx->fillRect(bx, by, barWidth, barHeight, fg);
        } else {
            gfx->drawRect(bx, by, barWidth, barHeight, fg);
        }
    }
}

/**
 * \brief Updates a single boolean-driven status icon on the lock screen.
 *
 * Adds the icon when transitioning to active, removes it when transitioning
 * to inactive, and updates the cached previous state. Performs no work when
 * the state is unchanged.
 *
 * \param icon Status icon identifier to toggle.
 * \param active Current desired active state.
 * \param last Reference to cached previous state, updated on change.
 */
static void updateStatusIcon(StatusIcon icon, bool active, bool& last) {
    if (active == last) return;
    if (active) {
        s_lockScreen->addStatusIcon(icon);
    } else {
        s_lockScreen->removeStatusIcon(icon);
    }
    last = active;
}

/**
 * \brief Updates the battery percentage indicator on the lock screen.
 *
 * Pushes the current percentage when a battery is present, otherwise sets
 * the indicator to the no-battery sentinel value (-1).
 */
static void updateBatteryIndicator() {
    bool present = s_deps.power->isBatteryPresent();
    uint32_t nowMs = static_cast<uint32_t>(esp_timer_get_time() / 1000ULL);

    if (present != s_lastBatteryPresent) {
        if (present) {
            s_lockScreen->removeStatusIcon(StatusIcon::NO_BATTERY);
            s_lockScreen->setBatteryPercent(s_deps.power->getBatteryPercent());
        } else {
            s_lockScreen->addStatusIcon(StatusIcon::NO_BATTERY);
            s_lockScreen->setBatteryPercent(0);
        }
        s_lastBatteryPresent = present;
        s_lastBatterySampleMs = nowMs;
        return;
    }

    if (!present) return;

    if (s_lastBatterySampleMs != 0 &&
        (nowMs - s_lastBatterySampleMs) < BATTERY_SAMPLE_INTERVAL_MS) {
        return;
    }
    s_lastBatterySampleMs = nowMs;
    s_lockScreen->setBatteryPercent(s_deps.power->getBatteryPercent());
}

/**
 * \brief Synchronizes lock-screen status icons with current hardware state.
 */
void updatePowerStatusIcons() {
    if (!s_lockScreen || !s_deps.power) return;

    const bool usbConnected = s_deps.power->isUsbConnected();
    const hal::ChargeStatus chargeStatus = s_deps.power->getChargeStatus();
    const bool charging = (chargeStatus == hal::ChargeStatus::FAST_CHARGE ||
                           chargeStatus == hal::ChargeStatus::PRE_CHARGE);

    auto* wifi = hal::getWifiControllerInstance();
    const bool wifiConnected = wifi && wifi->isConnected();

    auto* ble = hal::getBluetoothControllerInstance();
    const bool bleEnabled = ble && ble->isEnabled();

    const bool backgroundPlugin =
        cdc::plugin_manager::PluginManager::instance().hasBackgroundPlugin();

    updateStatusIcon(StatusIcon::USB, usbConnected, s_lastUsbConnected);
    updateStatusIcon(StatusIcon::USB_DATA, usbConnected && feedbackUsbDataActive(),
                     s_lastUsbData);
    updateStatusIcon(StatusIcon::CHARGING, charging, s_lastCharging);
    updateStatusIcon(StatusIcon::WIFI, wifiConnected, s_lastWifiConnected);
    updateStatusIcon(StatusIcon::BLE, bleEnabled, s_lastBleEnabled);

    // The beacon icon shows while the beacon sends or searches; the number of
    // badges found within the last hour only while it searches.
    auto& msg = cdc::msg::MessageTransfer::instance();
    const bool searching = msg.isBeaconSearchEnabled();
    updateStatusIcon(StatusIcon::BEACON, msg.isBeaconEnabled() || searching, s_lastBeacon);
    s_lockScreen->setBeaconCount(searching ? static_cast<int16_t>(msg.beaconSearchCount())
                                           : LockScreenView::NO_BEACON_COUNT);
    updateStatusIcon(StatusIcon::BACKGROUND, backgroundPlugin, s_lastBackgroundPlugin);
    updateStatusIcon(StatusIcon::USB_UNLOCKED, core::UsbKeepUnlocked::instance().isActive(),
                     s_lastUsbKeepUnlocked);
    updateStatusIcon(StatusIcon::LOCK,
                     s_deps.keypad && s_deps.keypad->isKeyLocked() &&
                         ViewStack::instance().current() == s_lockScreen,
                     s_lastKeyLocked);

    updateBatteryIndicator();
}

/**
 * \brief Updates the lock-screen clock/date once per minute.
 */
static void updateLockScreenClock() {
    time_t now = time(nullptr);
    struct tm* t = localtime(&now);
    if (!t || t->tm_min == s_lastMinute) return;

    s_lastMinute = t->tm_min;
    char buf[40];
    snprintf(buf, sizeof(buf), "%02d:%02d", t->tm_hour, t->tm_min);
    s_lockScreen->setClock(buf);
    snprintf(buf, sizeof(buf), "%02d.%02d.%04d", t->tm_mday, t->tm_mon + 1, t->tm_year + 1900);
    s_lockScreen->setDate(buf);
}

/**
 * \brief Keeps the status bar shared by the lock screen and the unlocked
 *        screen current while one of them is shown; a change redraws the
 *        unlocked screen.
 */
static void updateStatusBar() {
    if (!s_lockScreen) return;
    IView* top = ViewStack::instance().current();
    if (top != s_lockScreen && top != s_unlockedView) return;
    updatePowerStatusIcons();
    updateLockScreenClock();
    if (top == s_unlockedView && s_lockScreen->needsRender()) {
        s_lockScreen->clearDirty();  // covered; onResume() redraws it when revealed
        s_unlockedView->markDirty();
    }
}

/**
 * \brief True while a plugin holds the auto-lock off.
 */
static bool autoLockHeldOff() {
    return cdc::plugin_manager::PluginManager::instance().activePluginPreventsSleep();
}

/**
 * \brief Feeds the unlocked screen, while it is shown, the auto-lock state
 *        from the inactivity timer of the view stack.
 * \param nowMs Current time, on the clock of ViewStack::checkInactivity().
 */
static void updateUnlockedView(uint32_t nowMs) {
    auto& stack = ViewStack::instance();
    if (!s_unlockedView || stack.current() != s_unlockedView) return;
    s_unlockedView->setAutoLock(
        autoLockHeldOff(),
        UnlockedView::autoLockRemainingMs(INACTIVITY_TIMEOUT_MS, stack.idleMs(nowMs)),
        core::UsbKeepUnlocked::instance().isActive());
}

/**
 * \brief Opens the main menu above the unlocked screen.
 */
static void openMainMenu() {
    ViewStack::instance().push(s_mainMenu);
}

/**
 * \brief Handles lock-screen unlock request: opens PIN entry, or the first-PIN
 *        wizard on a badge that is not provisioned.
 */
static void onUnlockRequested() {
    s_transferUnlockCb = nullptr;  // a plain unlock answers no pending transfer
    s_transferUnlockUd = nullptr;
    ViewStack::instance().ignoreKeysUntilRelease();

    if (!core::PinManager::instance().isPinSet()) {
        if (s_pinSetupView) {
            s_pinSetupView->init(core::PinManager::BADGE_PIN_MIN, core::PinManager::BADGE_PIN_MAX);
            ViewStack::instance().push(s_pinSetupView);
        }
        return;
    }

    if (s_pinEntry) {
        s_pinEntry->clear();
        // Holding Y keeps the USB applets unlocked; offered only to a USB host.
        s_pinEntry->setOnLongConfirm(usb_host_enumerated() ? onPinSuccessKeepUsbUnlocked : nullptr,
                                     "core.hint_pin_keep_usb_unlocked");
        ViewStack::instance().push(s_pinEntry);
    }
}

/**
 * \brief PinChangeView change-callback for the first badge PIN.
 * \param currentPin Unused, the setup wizard has no current PIN.
 * \param newPin First badge PIN.
 * \return `true` if the badge is provisioned with it.
 */
static bool onInitialPinSet(const char* currentPin, const char* newPin) {
    (void)currentPin;
    return core::PinManager::instance().setInitialBadgePin(newPin);
}

/**
 * \brief Completion of the first-PIN wizard: a set PIN unlocks the badge (the
 *        unlocked screen replaces the wizard) and offers the onboarding once,
 *        a cancel closes the wizard.
 * \param success `true` once the PIN is stored, `false` on cancel.
 */
static void onPinSetupComplete(bool success) {
    if (success) {
        onPinSuccess();
        if (!onboardingOffered()) startOnboarding(true);
    } else {
        ViewStack::instance().pop();
    }
}

/**
 * \brief Stops the work other tasks do on stored data during a full wipe:
 *        unloads every plugin without running its code (a running plugin call
 *        is terminated) and quiesces the modules that serve USB hosts, which
 *        waits for the host request in progress.
 */
static void quiesceForWipe() {
    auto& plugins = cdc::plugin_manager::PluginManager::instance();
    uint8_t attempt = 0;
    do {
        plugins.unloadAllFromRam();
    } while (++attempt < WIPE_PLUGIN_UNLOAD_ATTEMPTS &&
             (plugins.hasActivePlugin() || plugins.hasBackgroundPlugin()));
    if (plugins.hasActivePlugin() || plugins.hasBackgroundPlugin()) {
        LOG_W(TAG, "Plugin still loaded at wipe start");
    }
    core::ModuleRegistry::instance().quiesceAll();
}

[[noreturn]] void runFullWipe() {
    const core::MainWatchdogPause pause;
    core::ModuleRegistry::instance().dispatchLock();
    core::selfDestruct(hal::getSecureElementInstance(), BUILD_PROFILE_BYTE, quiesceForWipe);
}

/**
 * \brief Verifies entered badge PIN against secure PinManager state.
 * \param pin Null-terminated PIN text.
 * \return `true` if PIN is valid, otherwise `false`.
 */
static bool onPinVerify(const char* pin) {
    auto& pm = core::PinManager::instance();
    // Duress check runs before the badge-PIN verify. The duress PIN is forced
    // distinct from the badge PIN at set time, so the order is unambiguous.
    if (pm.hasDuressPin() && pm.isDuressPin(pin)) {
        runFullWipe();
    }
    return pm.verifyBadgePin(pin, core::PinManager::PinInput::KEYPAD);
}

/**
 * \brief Confirmed factory reset of a badge whose PIN record is lost.
 * \param userData Unused.
 */
static void onFactoryResetConfirmed(void* userData) {
    (void)userData;
    if (core::PinManager::instance().isWipeRequired()) {
        runFullWipe();
    }
}

/**
 * \brief Factory-reset request of the PIN entry: asks on the badge before the
 *        full wipe runs.
 */
static void onFactoryResetRequested() {
    showConfirm(ui::tr("core.factory_reset_confirm"), onFactoryResetConfirmed, nullptr,
                ConfirmView::Icon::WARNING);
}

/**
 * \brief PinChangeView change-callback for the duress-PIN setup flow.
 *
 * Step 1 of the wizard already verified the current badge PIN, so the current
 * PIN is ignored here. Arms the duress PIN via PinManager (rejects a duress
 * PIN equal to the badge PIN).
 *
 * \param currentPin Verified badge PIN (unused).
 * \param newPin New duress PIN.
 * \return `true` if the duress PIN was set.
 */
static bool onDuressPinSet(const char* currentPin, const char* newPin) {
    (void)currentPin;
    return core::PinManager::instance().setDuressPin(newPin);
}

/**
 * \brief Opens the duress / self-destruct PIN setup wizard.
 *
 * Reuses the PIN-change wizard: step 1 re-authenticates with the badge PIN,
 * steps 2-3 enter and confirm the new duress PIN.
 */
void showDuressPinSetup() {
    if (!s_duressPinView) return;
    s_duressPinView->init(core::PinManager::BADGE_PIN_MIN, core::PinManager::BADGE_PIN_MAX);
    ViewStack::instance().push(s_duressPinView);
}

/**
 * \brief Handles successful unlock: the unlocked screen replaces the PIN entry,
 *        then the unlock hooks run.
 */
static void onPinSuccess() {
    ViewStack::instance().replace(s_unlockedView);
    core::ModuleRegistry::instance().dispatchUnlock();
    if (s_deps.display) s_deps.display->backlightOn();

    // A BLE transfer accepted on the lock screen (pairing or consent) is answered
    // only now, so it continues on the freshly unlocked badge.
    if (s_transferUnlockCb) {
        auto cb = s_transferUnlockCb;
        void* ud = s_transferUnlockUd;
        s_transferUnlockCb = nullptr;
        s_transferUnlockUd = nullptr;
        cb(ud);
    }
}

/**
 * \brief Starts the USB keep-unlocked mode with the time limit from Settings;
 *        UsbKeepUnlocked reports the started mode.
 * \return false without an enumerated USB host.
 */
static bool startUsbKeepUnlocked() {
    const uint32_t nowMs = static_cast<uint32_t>(esp_timer_get_time() / 1000ULL);
    return core::UsbKeepUnlocked::instance().activate(usb_host_enumerated(), nowMs,
                                                      settings::usbUnlockLimitMin());
}

/**
 * \brief Unlocks the badge and starts the USB keep-unlocked mode.
 */
static void onPinSuccessKeepUsbUnlocked() {
    onPinSuccess();
    (void)startUsbKeepUnlocked();  // without a host the badge is unlocked as usual
}

/** \brief Switches the USB keep-unlocked mode on (needs a USB host) or off. */
static void toggleUsbKeepUnlocked() {
    auto& mode = core::UsbKeepUnlocked::instance();
    if (mode.isActive()) {
        mode.end();
        showToastInfo(ui::tr("core.usb_keep_unlocked_off"));
    } else if (!startUsbKeepUnlocked()) {
        showToastError(ui::tr("core.usb_no_host"));
    }
}

static const char* usbKeepUnlockedLabel() {
    return ui::tr(core::UsbKeepUnlocked::instance().isActive() ? "core.usb_keep_unlocked_on"
                                                               : "core.usb_keep_unlocked_off");
}

/** \brief Switches the frontlight on or off, as the lock screen menu does. */
static void toggleLight() {
    if (s_lockScreen) s_lockScreen->toggleBacklight();
}

static const char* lightLabel() {
    const bool on = s_deps.display && s_deps.display->isBacklightOn();
    return ui::tr(on ? "core.light_on" : "core.light_off");
}

/** \brief Actions of the unlocked screen that have no menu entry of their own. */
static const MenuAction kUnlockedActions[] = {
    {"usb.keep_unlocked", "core.usb_keep_unlocked", toggleUsbKeepUnlocked, IconId::LOCK, usbKeepUnlockedLabel},
    {"light.power",       "core.light",             toggleLight,           IconId::SUN,  lightLabel},
    {"battery.details",   "core.battery_details",   showBatteryDetails,    IconId::INFO},
};
static MenuActionTable s_unlockedActions(kUnlockedActions, std::size(kUnlockedActions));

/**
 * \brief Wake the screen and start the PIN-unlock flow for a transfer accepted
 *        on the lock screen.
 *
 * On a successful unlock `onUnlocked(userData)` runs (so the caller answers the
 * pending request and the transfer continues on the unlocked badge); on cancel
 * or lockout the badge stays locked and the callback never fires.
 */
void requestUnlockForTransfer(void (*onUnlocked)(void*), void* userData) {
    if (s_deps.display) s_deps.display->backlightOn();
    ViewStack::instance().popToRoot();  // closes a PIN entry that is already open
    onUnlockRequested();            // clears any stale callback, pushes PIN entry
    s_transferUnlockCb = onUnlocked;
    s_transferUnlockUd = userData;
}

/**
 * \brief Locks the badge: module lock hooks, end of the serial sessions, end
 *        of the USB keep-unlocked mode for a manual lock, and the stop of the
 *        foreground plugin. Runs whenever the view stack reaches the lock screen.
 */
static void lockBadge() {
    auto& registry = core::ModuleRegistry::instance();
    const bool wasUnlocked = !registry.isLocked();
    registry.dispatchLock();
    wipeBackupPassphrase();
    if (wasUnlocked) serial::SerialCmd::requestSessionEnd(CONSOLE_ROUTE_ALL);
    if (wasUnlocked && !s_inactivityLockActive) core::UsbKeepUnlocked::instance().end();
    cdc::plugin_manager::PluginManager::instance().requestStopActivePlugin();
}

/** \brief Passes of lockToRoot() over a view stack that an exclusive owner holds. */
static constexpr uint8_t LOCK_CLOSE_ATTEMPTS = 3;

/**
 * \brief Closes every view above the lock screen and locks the badge. A
 *        plugin that takes the exclusive lock again meanwhile does not keep it
 *        unlocked: the badge locks after the first pass, and a locked badge
 *        refuses the plugin's UI calls.
 */
static void lockToRoot() {
    auto& stack = ViewStack::instance();
    for (uint8_t attempt = 0; attempt < LOCK_CLOSE_ATTEMPTS; ++attempt) {
        stack.cancelExclusive();
        // Confirmations, menus and notices opened while unlocked end with the session.
        if (!core::ModuleRegistry::instance().isLocked()) {
            while (stack.hasModal()) stack.hideModal();
        }
        stack.popToRoot();
        if (!core::ModuleRegistry::instance().isLocked()) lockBadge();
        if (stack.depth() <= 1) return;
    }
    LOG_E(TAG, "Badge locked with %u views left open", static_cast<unsigned>(stack.depth()));
}

/**
 * \brief Returns the UI to the root lock screen for the inactivity auto-lock.
 */
static void lockForInactivity() {
    auto& stack = ViewStack::instance();
    s_autoLockDue = false;
    s_inactivityLockActive = true;
    lockToRoot();
    s_inactivityLockActive = false;
    stack.ignoreKeysUntilRelease();
}

/**
 * \brief Locks UI back to root lock-screen state on inactivity timeout, or
 *        once the host request running at that moment has ended.
 */
static void onInactivityTimeout() {
    // No auto-lock while a prevent_sleep plugin holds the foreground.
    if (autoLockHeldOff()) {
        ViewStack::instance().resetInactivityTimer();
        return;
    }
    if (s_autoLockDue) return;
    const uint32_t nowMs = static_cast<uint32_t>(esp_timer_get_time() / 1000ULL);
    if (core::HostOperation::runningSince(nowMs)) {
        s_autoLockDue = true;
        s_autoLockDueMs = nowMs;
        return;
    }
    lockForInactivity();
}

/**
 * \brief Applies an inactivity auto-lock that waited for a host request, as
 *        soon as that request has ended.
 */
static void applyDeferredAutoLock() {
    if (s_autoLockDue && !core::HostOperation::runningSince(s_autoLockDueMs)) {
        lockForInactivity();
    }
}

/**
 * \brief Dispatches a long press to the view stack.
 * \param key Key character.
 */
static void dispatchLongPress(char key) {
    InputResult result = ViewStack::instance().dispatchLongPress(key);
    // Long press 5 that no view claims repeats the speech output of the screen with the status line.
    if (key == '5' && result == ui::InputResult::IGNORED) A11yAnnouncer::instance().repeat(true);
#if FEATURE_EPD_LONGPRESS_FULL_REFRESH
    // Global anti-ghosting gesture: long-press '5' forces a manual FULL
    // refresh when no view claimed the press (T9 input etc. keep priority).
    if (key == '5' && result == ui::InputResult::IGNORED) {
        ViewStack::instance().forceFullRefresh();
    }
#else
    (void)result;
#endif
}

/** \brief Whether the lock screen takes the keys: no view or modal covers it. */
static bool lockScreenTakesKeys() {
    auto& stack = ViewStack::instance();
    return stack.depth() == 1 && !stack.hasModal();
}

/// Keyboard events dispatched per UI pass at most.
static constexpr uint8_t KEYBOARD_EVENTS_PER_PASS = 8;

/**
 * \brief Dispatches the queued keys of an external keyboard under the rules of
 *        the keypad: dropped while keys are ignored (a prompt just appeared)
 *        and while a feedback report waits, and dropped on the lock screen
 *        while the key lock is engaged; a long Escape is the long N.
 * \param nowMs Monotonic time in milliseconds.
 * \return true if a key was taken.
 */
static bool processKeyboardInput(uint32_t nowMs) {
    auto& kbd = KeyboardInput::instance();
    auto& stack = ViewStack::instance();
    if (lockScreenTakesKeys() && s_deps.keypad && s_deps.keypad->isKeyLocked()) {
        kbd.clear();
        return false;
    }
    bool taken = false;
    KeyboardEvent ev;
    for (uint8_t n = 0; n < KEYBOARD_EVENTS_PER_PASS && kbd.take(&ev); ++n) {
        taken = true;
        if (stack.keysIgnored()) {
            kbd.clear();
            break;
        }
        const bool cancel = ev.kind == KeyboardEvent::Kind::CANCEL;
        const char key = keypadKeyFor(ev);
        if (feedbackDropsKey(feedbackReportWaiting(), stack.exclusiveOwner() != nullptr,
                             FrameSequencer::anyRunning(), cancel, key)) {
            stack.resetInactivityTimer();
        } else if (cancel) {
            dispatchLongPress(keypad_key::NO);
        } else {
            stack.dispatchKeyboard(ev);
        }
    }
    if (taken) {
        SleepManager::instance().resetTimer(nowMs);
        s_autoLockDue = false;
    }
    return taken;
}

/**
 * \brief Anti-block instant lock: force the badge into a clean locked state.
 *
 * Triggered by the reserved N+Y rescue chord. Cancels the exclusive owner of
 * the view stack (an open FIDO2 prompt is denied), dismisses all modals and
 * views back to the lock screen, which locks the badge, and then unloads every
 * loaded plugin without running its code, so the badge recovers from a wedged
 * view or undefined UI state without a hardware reset. Ends the USB
 * keep-unlocked mode.
 */
static void performAntiBlockLock() {
    core::UsbKeepUnlocked::instance().end();
    auto& stack = ViewStack::instance();
    lockToRoot();
    cdc::plugin_manager::PluginManager::instance().unloadAllFromRam();

    while (stack.hasModal()) stack.hideModal();
    stack.popToRoot();

    stack.ignoreKeysUntilRelease();
    if (s_lockScreen) s_lockScreen->markDirty();
}

/**
 * \brief Acts on a battery level the policy entered.
 *
 * LOW publishes POWER_BATTERY_LOW and shows a notice. CRITICAL and EMPTY
 * publish POWER_BATTERY_CRITICAL, lock the badge, unload every plugin, show
 * the battery-critical screen and stop: CRITICAL enters deep sleep with key and
 * alarm wakeup, EMPTY disconnects the battery and falls back to deep sleep with
 * key wakeup only if the charger refuses.
 * \param level Level entered, above NORMAL.
 */
static void actOnBatteryLevel(core::BatteryLevel level) {
    auto& bus = core::EventBus::instance();
    if (level == core::BatteryLevel::LOW) {
        LOG_W(TAG, "Battery low");
        if (!bus.publish(core::EventType::POWER_BATTERY_LOW)) {
            LOG_E(TAG, "Event queue full, battery low lost");
        }
        showToastAlert(ui::tr("core.battery_low"), BATTERY_LOW_NOTICE_MS);
        return;
    }

    LOG_W(TAG, "Battery %s, stopping", level == core::BatteryLevel::EMPTY ? "empty" : "critical");
    if (!bus.publish(core::EventType::POWER_BATTERY_CRITICAL)) {
        LOG_E(TAG, "Event queue full, battery critical lost");
    }
    if (!bus.publish(core::EventType::SYSTEM_SLEEP)) {
        LOG_E(TAG, "Event queue full, sleep event lost");
    }
    bus.process();
    performAntiBlockLock();
    if (s_deps.display) s_deps.display->backlightOff();
    s_lockScreen->renderBatteryCriticalScreen();
    console_flush();
    if (level == core::BatteryLevel::EMPTY) s_deps.power->disconnectBattery();
    s_deps.sleep->enterDeepSleep(level != core::BatteryLevel::EMPTY);
}

/**
 * \brief Feeds the battery policy one sample every BATTERY_SAMPLE_INTERVAL_MS
 *        and acts on a level above the one acted on last. With USB power the
 *        policy rests at NORMAL. CRITICAL and EMPTY wait while an alarm rings.
 * \param nowMs Current uptime in milliseconds.
 */
void serviceBatteryPolicy(uint32_t nowMs) {
    if (!s_deps.power || !s_deps.sleep || !s_lockScreen) return;
    if (s_lastPolicySampleMs != 0 && nowMs - s_lastPolicySampleMs < BATTERY_SAMPLE_INTERVAL_MS) return;
    s_lastPolicySampleMs = nowMs;

    const bool usb = s_deps.power->isUsbConnected() || usb_host_enumerated();
    const core::BatteryLevel level =
        s_batteryPolicy.update(usb ? 0 : s_deps.power->getBatteryVoltage(), usb);
    if (level <= s_batteryActedLevel) {
        s_batteryActedLevel = level;
        return;
    }
    if (level >= core::BatteryLevel::CRITICAL && AlarmService::instance().isRinging()) return;
    s_batteryActedLevel = level;
    actOnBatteryLevel(level);
}

/** \brief True while the charger reports pre-charge or fast charge. */
static bool chargerCharging() {
    const hal::ChargeStatus status = s_deps.power->getChargeStatus();
    return status == hal::ChargeStatus::FAST_CHARGE || status == hal::ChargeStatus::PRE_CHARGE;
}

/**
 * \brief Publishes POWER_CHARGING when charging starts (value 1) or stops
 *        (value 0).
 */
static void serviceChargingEvent() {
    if (!s_deps.power) return;
    const bool charging = chargerCharging();
    if (charging == s_chargingPublished) return;
    if (!core::EventBus::instance().publish(core::EventType::POWER_CHARGING, charging ? 1 : 0)) {
        LOG_W(TAG, "Event queue full, charging change waits");
        return;
    }
    s_chargingPublished = charging;
}

/**
 * \brief Publishes TIMER_TICK every TIMER_TICK_PERIOD_MS with the uptime in
 *        seconds as value.
 * \param nowMs Current uptime in milliseconds.
 */
static void serviceTimerTick(uint32_t nowMs) {
    if (nowMs - s_lastTimerTickMs < TIMER_TICK_PERIOD_MS) return;
    s_lastTimerTickMs = nowMs;
    if (!core::EventBus::instance().publish(core::EventType::TIMER_TICK, nowMs / 1000)) {
        LOG_W(TAG, "Event queue full, timer tick dropped");
    }
}

static void showPluginList();
static void showToolsMenu();

/** \brief Fixed main-menu entries after the module entries, in MainMenuFixed order. */
static const MenuAction kMainFixed[MAIN_MENU_FIXED_COUNT] = {
    {"main.plugins",  "core.plugins",  showPluginList,   IconId::PLUGIN},
    {"main.alarms",   "core.alarms",   showAlarmMenu,    IconId::ALARM},
    {"main.tools",    "core.tools",    showToolsMenu,    IconId::GEAR},
    {"main.settings", "core.settings", showSettingsMenu, IconId::GEAR},
};
static MenuActionTable s_mainActions(kMainFixed, MAIN_MENU_FIXED_COUNT);

/**
 * \brief Rebuilds main menu entries including dynamically provided modules.
 */
void rebuildMainMenu() {
    auto& moduleReg = core::ModuleRegistry::instance();

    s_mainMenuPluginCount = moduleReg.getMenuItems(
        core::MenuLocation::MAIN_MENU,
        s_mainMenuModuleItems,
        MAIN_MENU_MAX_ITEMS - MAIN_MENU_FIXED_COUNT
    );

    for (uint8_t i = 0; i < s_mainMenuPluginCount; i++) {
        s_mainMenuItems[i] = {s_mainMenuModuleItems[i].label, 0, false, nullptr, s_mainMenuModuleItems[i].id};
    }
    for (uint8_t i = 0; i < MAIN_MENU_FIXED_COUNT; i++) {
        s_mainMenuItems[s_mainMenuPluginCount + i] = {ui::tr(kMainFixed[i].labelKey), 0, false, nullptr,
                                                      kMainFixed[i].id};
    }

    if (s_mainMenu) {
        s_mainMenu->init(ui::tr("core.main_menu"), s_mainMenuItems, getMainMenuCount());
    }
}

ListView* mainMenuView() {
    return s_mainMenu;
}

static void openBrightnessSlider();
static void openSleepSlider();
static void openUsbUnlockLimitSlider();
static void openLanguageMenu();
static void openPinChange();
static void showUsbMenu();
static void toggleListNav();

static const char* listNavLabel() {
    return ui::tr(listNumbers() ? "core.list_nav_numbers" : "core.list_nav_scroll");
}

/** \brief Settings status icon of the Bluetooth entry: `*` while BLE is on. */
static uint8_t bluetoothIcon() {
    auto* ble = hal::getBluetoothControllerInstance();
    return static_cast<uint8_t>(ble && ble->isEnabled() ? '*' : 0);
}

/** \brief Tools: the apps and actions of the started modules. */
static ModuleMenu s_toolsMenu("core.tools", core::MenuLocation::TOOLS_MENU, nullptr, 0);

/** \brief Settings: connections first, then the badge options, module settings, Expert last. */
static const ModuleMenu::Entry kSettingsTop[] = {
    {"settings.wifi",       "core.wifi_menu",   showWifiMainMenu,             IconId::WIFI},
    {"settings.bluetooth",  "core.bluetooth",   showBluetoothMenu,            IconId::BLUETOOTH, nullptr,
     bluetoothIcon},
    {"settings.usb",        "core.usb",         showUsbMenu,                  IconId::USB},
    {"settings.brightness", "core.brightness",  openBrightnessSlider,         IconId::SUN},
    {"settings.language",   "core.language",    openLanguageMenu,             IconId::GLOBE},
    {"settings.list_nav",   "core.list_nav",    toggleListNav,                IconId::NONE, listNavLabel},
    {"settings.date",       "core.set_date",    showDateInput,                IconId::CALENDAR},
    {"settings.time",       "core.set_time",    showTimeInput,                IconId::ALARM},
    {"settings.timezone",   "core.timezone",    showTimezoneSlider,           IconId::GLOBE},
    {"settings.auto_sleep", "core.auto_sleep",  openSleepSlider},
    {"settings.badge_text", "core.badge_text",  settings::startBadgeTextEdit, IconId::CARD},
    {"settings.pin",        "core.change_pin",  openPinChange,                IconId::LOCK},
    {"settings.favorites",  "core.favorites",   showFavoritesEditor,          IconId::STAR},
};
static const ModuleMenu::Entry kSettingsBottom[] = {
    {"settings.expert",     "core.expert",      showExpertMenu,               IconId::GEAR},
};
static ModuleMenu s_settingsMenu("core.settings", core::MenuLocation::SETTINGS_MENU,
                                 kSettingsTop, std::size(kSettingsTop),
                                 kSettingsBottom, std::size(kSettingsBottom));

/** \brief Settings > USB: the USB services, the keep-unlocked limit and the USB module settings. */
static const ModuleMenu::Entry kUsbTop[] = {
    {"usb.services",     "core.usb_services",     showUsbServicesMenu,      IconId::USB},
    {"usb.unlock_limit", "core.usb_unlock_limit", openUsbUnlockLimitSlider, IconId::LOCK},
};
static ModuleMenu s_usbMenu("core.usb", core::MenuLocation::USB_MENU, kUsbTop, std::size(kUsbTop));

/** \brief Switches the list navigation between scroll and numbers. */
static void toggleListNav() {
    if (!setListNav(listNumbers() ? ListNav::SCROLL : ListNav::NUMBERS)) {
        showToastError(ui::tr("core.failed"));
        return;
    }
    s_settingsMenu.rebuild();
}

/** \brief Opens Settings > USB. */
static void showUsbMenu() {
    s_usbMenu.show();
}

/**
 * \brief Rebuilds tools menu entries from the started modules.
 */
static void rebuildToolsMenu() {
    s_toolsMenu.rebuild();
}

/**
 * \brief Rebuilds all translatable menu labels and the PIN entry title, and
 *        refreshes visible menus.
 */
static void rebuildMenuLabels() {
    if (s_pinEntry) s_pinEntry->setTitle(ui::tr("core.enter_pin"));
    s_settingsMenu.rebuild();
    s_usbMenu.rebuild();
    rebuildMainMenu();
    rebuildToolsMenu();
    rebuildBluetoothMenu();
}

/**
 * \brief Handles main-menu selection and dispatches configured destination views.
 * \param index Selected item index.
 * \param userData Optional callback user data.
 */
static void onMainMenuSelect(uint16_t index, void* userData) {
    (void)userData;

    // Module items first
    if (index < s_mainMenuPluginCount) {
        openModuleMenuItem(s_mainMenuModuleItems[index]);
        return;
    }
    index -= s_mainMenuPluginCount;
    if (index < MAIN_MENU_FIXED_COUNT) kMainFixed[index].run();
}

/** \brief Opens the list of the installed plugins. */
static void showPluginList() {
    if (!s_pluginListView) s_pluginListView = new cdc::plugin_manager::PluginListView();
    ViewStack::instance().push(s_pluginListView);
}

/** \brief Opens Tools. */
static void showToolsMenu() {
    s_toolsMenu.show();
}

void showSettingsMenu() {
    s_settingsMenu.show();
}

/** \brief Brightness slider covered or closed: the pre-open level applies. */
static void onBrightnessSliderHidden(void*) {
    settings::onBrightnessCancel();
}

/** \brief Brightness slider shown again: its previewed level applies. */
static void onBrightnessSliderShown(void*) {
    settings::onBrightnessChange(s_brightnessSlider->getValue());
}

/**
 * \brief Opens the brightness slider at the current level. Every exit
 *        restores that level (N, long N, auto-lock, any removal); Y then
 *        applies and stores the chosen one.
 */
static void openBrightnessSlider() {
    if (!s_brightnessSlider) s_brightnessSlider = new SliderView();
    s_brightnessSlider->init(ui::tr("core.brightness"), 0, settings::BRIGHTNESS_MAX_PERCENT,
                             settings::beginBrightnessPreview(), 1, "%");
    s_brightnessSlider->setStepCallback(settings::brightnessStepCallback);
    s_brightnessSlider->setOnSave(settings::onBrightnessSave);
    s_brightnessSlider->setOnChange(settings::onBrightnessChange);
    s_brightnessSlider->setLifecycleHooks(onBrightnessSliderHidden, onBrightnessSliderShown, nullptr);
    ViewStack::instance().push(s_brightnessSlider);
}

/**
 * \brief Opens the auto-sleep slider at the stored interval.
 */
static void openSleepSlider() {
    if (!s_sleepSlider) s_sleepSlider = new SliderView();
    s_sleepSlider->init(ui::tr("core.auto_sleep"), 0, settings::AUTO_SLEEP_MAX_MIN, settings::sleepIntervalMin(), 1,
                        ui::tr("core.minutes"));
    s_sleepSlider->setZeroLabel(ui::tr("core.never"));
    s_sleepSlider->setOnSave(settings::onSleepIntervalSave);
    ViewStack::instance().push(s_sleepSlider);
}

/**
 * \brief Opens the USB keep-unlocked time limit slider at the stored limit.
 */
static void openUsbUnlockLimitSlider() {
    if (!s_usbUnlockLimitSlider) s_usbUnlockLimitSlider = new SliderView();
    s_usbUnlockLimitSlider->init(ui::tr("core.usb_unlock_limit"), core::UsbKeepUnlocked::LIMIT_NONE,
                                 core::UsbKeepUnlocked::LIMIT_MAX_MIN, settings::usbUnlockLimitMin(),
                                 core::UsbKeepUnlocked::LIMIT_STEP_MIN, ui::tr("core.minutes"));
    s_usbUnlockLimitSlider->setZeroLabel(ui::tr("core.no_limit"));
    s_usbUnlockLimitSlider->setOnSave(settings::onUsbUnlockLimitSave);
    ViewStack::instance().push(s_usbUnlockLimitSlider);
}

/** \brief Daylight saving question answered with Y: switches it on. */
static void onDaylightSavingOn(void*) {
    if (!settings::saveDaylightSaving(true)) showToastError(ui::tr("core.failed"));
}

/** \brief Daylight saving question answered with N: switches it off. */
static void onDaylightSavingOff(void*) {
    if (!settings::saveDaylightSaving(false)) showToastError(ui::tr("core.failed"));
}

/**
 * \brief Saves the timezone slider value, then asks whether daylight saving
 *        time is on.
 * \param value Offset minus hal::TZ_OFFSET_MIN_HOURS.
 */
static void onTimezoneSliderSave(uint16_t value) {
    settings::onTimezoneSave(value);
    showConfirm(ui::tr("core.dst_question"), onDaylightSavingOn, onDaylightSavingOff);
}

/**
 * \brief Opens the timezone slider at the stored offset; saving it asks for
 *        daylight saving time.
 */
void showTimezoneSlider() {
    if (!s_timezoneSlider) s_timezoneSlider = new SliderView();
    auto* rtcTz = hal::getRtcInstance();
    int8_t currentTz = rtcTz ? rtcTz->getTimezoneOffset() : 0;
    uint16_t tzSliderValue = static_cast<uint16_t>(currentTz - hal::TZ_OFFSET_MIN_HOURS);
    s_timezoneSlider->init(ui::tr("core.timezone"), 0, hal::TZ_OFFSET_MAX_HOURS - hal::TZ_OFFSET_MIN_HOURS,
                           tzSliderValue, 1, "h");
    s_timezoneSlider->setDisplayOffset(hal::TZ_OFFSET_MIN_HOURS);
    s_timezoneSlider->setOnSave(onTimezoneSliderSave);
    ViewStack::instance().push(s_timezoneSlider);
}

/**
 * \brief Opens the date editor at the current local date, day field first.
 */
void showDateInput() {
    if (!s_dateInput) s_dateInput = new DateInputView();
    time_t now = time(nullptr);
    struct tm* tm = localtime(&now);
    s_dateInput->init(ui::tr("core.set_date"),
                      tm ? tm->tm_mday : 1,
                      tm ? tm->tm_mon + 1 : 1,
                      tm ? tm->tm_year + 1900 : 2026);
    s_dateInput->setOnConfirm(settings::onDateConfirm);
    ViewStack::instance().push(s_dateInput);
}

/**
 * \brief Opens the time editor at the current local time, hour field first.
 */
void showTimeInput() {
    if (!s_timeInput) s_timeInput = new TimeInputView();
    time_t now = time(nullptr);
    struct tm* tm = localtime(&now);
    s_timeInput->init(ui::tr("core.set_time"),
                      tm ? tm->tm_hour : 12,
                      tm ? tm->tm_min : 0);
    s_timeInput->setOnConfirm(settings::onTimeConfirm);
    ViewStack::instance().push(s_timeInput);
}

/**
 * \brief Opens the language picker with the languages present now.
 */
static void openLanguageMenu() {
    showLanguageMenu(nullptr);
}

void showLanguageMenu(const char* hint) {
    if (!s_languageMenu) return;
    rebuildLanguageMenu();
    s_languageMenu->setHint(hint);
    ViewStack::instance().push(s_languageMenu);
}

/**
 * \brief Opens the badge PIN change wizard.
 */
static void openPinChange() {
    if (!s_pinChangeView) return;
    s_pinChangeView->init(core::PinManager::BADGE_PIN_MIN, core::PinManager::BADGE_PIN_MAX);
    ViewStack::instance().push(s_pinChangeView);
}

/**
 * \brief Rebuilds the language picker from the overlay files on the plugins FAT.
 *
 * The list always starts with English (in-code) followed by one entry per
 * `lang_<code>.json` discovered by I18n, each labelled with the file's own
 * `core.lang_name`, and ends with "Download languages", which the menu key
 * also opens.
 */
static void rebuildLanguageMenu() {
    if (!s_languageMenu) return;
    auto& i18n = I18n::instance();

    s_languageCount = 0;
    auto addLanguage = [&](const char* code) {
        if (s_languageCount >= MAX_LANGUAGES) return;
        std::strncpy(s_languageCodes[s_languageCount], code,
                     sizeof(s_languageCodes[0]) - 1);
        s_languageCodes[s_languageCount][sizeof(s_languageCodes[0]) - 1] = '\0';
        std::snprintf(s_languageNames[s_languageCount], sizeof(s_languageNames[0]), "%s",
                      i18n.languageName(code));
        s_languageItems[s_languageCount] = {s_languageNames[s_languageCount], 0, false, nullptr};
        ++s_languageCount;
    };

    addLanguage("en");
    for (const auto& lang : i18n.availableOverlayLanguages()) {
        addLanguage(lang.code.c_str());
    }

    s_languageItems[s_languageCount] = {ui::tr("core.lang_download"), 0, false, nullptr};
    s_languageMenu->init(ui::tr("core.language"), s_languageItems, s_languageCount + 1);
    s_languageMenu->setOnSelect(onLanguageSelect);
    s_languageMenu->setOnMenu(onLanguageMenuKey);

    for (uint16_t i = 0; i < s_languageCount; ++i) {
        if (i18n.getLanguageCode() == s_languageCodes[i]) {
            s_languageMenu->setSelection(i);
            break;
        }
    }
}

/**
 * \brief Applies the selected UI language and rebuilds translated menus.
 * \param index Selected language item index.
 * \param userData Optional callback user data.
 */
static void onLanguageSelect(uint16_t index, void* userData) {
    (void)userData;
    if (index == s_languageCount) {
        cdc::plugin_manager::showLanguageDownload();
        return;
    }
    if (index > s_languageCount) return;

    I18n::instance().setLanguageCode(s_languageCodes[index]);
    cdc::plugin_manager::PluginManager::instance().reloadActiveLangOverlay();
    if (ViewStack::instance().current() == s_languageMenu) ViewStack::instance().pop();
}

/**
 * \brief Menu key of the language picker: opens "Download languages".
 */
static void onLanguageMenuKey(uint16_t index, void* userData) {
    (void)index;
    (void)userData;
    cdc::plugin_manager::showLanguageDownload();
}

/**
 * \brief Returns whether the badge is currently locked.
 * \return `true` from boot or the last return to the lock screen until the
 *         next successful unlock, including while a PIN entry is open.
 */
bool isBadgeLocked() {
    return core::ModuleRegistry::instance().isLocked();
}

/**
 * \brief Pairing request, invoked on the nimble_host task.
 * \param connHandle BLE connection handle being paired.
 * \param passkey Six-digit code: compared with the remote host, or typed into it.
 * \param passkeyEntry `true` for Passkey Entry, `false` for numeric comparison.
 *
 * Touches no UI: parks the request under s_blePendingMutex and defers the prompt
 * to the main task via BLE_PAIRING_REQUEST. The controller hands over one
 * request at a time and refuses others until this one is answered.
 */
static void requestBlePairing(uint16_t connHandle, uint32_t passkey, bool passkeyEntry) {
    {
        core::MutexGuard guard(s_blePendingMutex);
        s_pendingPairing = {true, connHandle, passkey, passkeyEntry};
    }
    if (!core::EventBus::instance().publish(core::EventType::BLE_PAIRING_REQUEST)) {
        {
            core::MutexGuard guard(s_blePendingMutex);
            s_pendingPairing.valid = false;
        }
        auto* ble = hal::getBluetoothControllerInstance();
        if (ble) ble->respondToPairing(connHandle, passkey, false);
    }
}

static void onBleNumericComparison(uint16_t connHandle, uint32_t passkey) {
    requestBlePairing(connHandle, passkey, false);
}

static void onBlePasskeyDisplay(uint16_t connHandle, uint32_t passkey) {
    requestBlePairing(connHandle, passkey, true);
}

/**
 * \brief End of a link's authentication, invoked on the nimble_host task: lets
 *        the main task drop a lock-screen pairing that no longer waits.
 */
static void onBleAuthComplete(bool success) {
    (void)success;
    // A lost event only delays the cleanup: the controller ignores answers to
    // pairings that no longer wait.
    (void)core::EventBus::instance().publish(core::EventType::BLE_PAIRING_REQUEST);
}

/**
 * \brief Main-task handler for pairing requests and pairing ends.
 * \param evt Unused event payload; the request is read from s_pendingPairing.
 *
 * A lock-screen pairing that no longer waits loses its unlock callback. A new
 * request is shown as a modal prompt (ViewStack::showModalPrompt). When locked,
 * accepting it requires the badge PIN first. A request that cannot be shown,
 * for example over an open PIN entry or an open pairing prompt, is rejected.
 */
static void onBlePairingRequestEvent(const core::Event& evt) {
    (void)evt;
    auto* ble = hal::getBluetoothControllerInstance();
    if (s_lockedPairing.valid &&
        !(ble && ble->isPairingPending(s_lockedPairing.connHandle, s_lockedPairing.passkey))) {
        s_lockedPairing.valid = false;
        if (s_transferUnlockCb == onBlePairingUnlocked) {
            s_transferUnlockCb = nullptr;
            s_transferUnlockUd = nullptr;
        }
    }

    PendingPairing req;
    {
        core::MutexGuard guard(s_blePendingMutex);
        req = s_pendingPairing;
        s_pendingPairing.valid = false;
    }
    if (!req.valid) return;

    if (!s_pairingPrompt) {
        s_pairingPrompt = new BlePairingPromptView();
    }
    if (s_pairingPrompt->isOpen()) {
        if (ble) ble->respondToPairing(req.connHandle, req.passkey, false);
        return;
    }
    s_pairingPrompt->prepare(req.connHandle, req.passkey, req.passkeyEntry);
    s_pairingPrompt->setBadgePairing(ble && ble->isBadgePairing(req.connHandle));

    const bool locked = isBadgeLocked();
    if (locked) {
        // Mirror the FIDO2 locked flow: wake the screen and show the request, but
        // gate acceptance behind the badge PIN. Accepting drives the unlock flow;
        // the pairing is answered (and the transfer continues) only after unlock.
        if (s_deps.display) s_deps.display->backlightOn();
        s_pairingPrompt->setOnLockedAccept(onBlePairingLockedAccept, nullptr);
    }
    if (!ViewStack::instance().showModalPrompt(s_pairingPrompt)) {
        if (ble) ble->respondToPairing(req.connHandle, req.passkey, false);
        return;
    }
    if (locked) s_lockedPairing = req;
}

/** \brief Answers the lock-screen-accepted pairing once the unlock PIN succeeds. */
static void onBlePairingUnlocked(void* /*userData*/) {
    if (!s_lockedPairing.valid) return;
    s_lockedPairing.valid = false;
    auto* ble = hal::getBluetoothControllerInstance();
    if (ble) ble->respondToPairing(s_lockedPairing.connHandle, s_lockedPairing.passkey, true);
}

/**
 * \brief Lock-screen accept of a pairing.
 *
 * The pairing code was already confirmed on the prompt; now require the badge
 * PIN. On success onPinSuccess() unlocks and answers the pairing, after which
 * the transfer's consent prompt surfaces on the unlocked badge.
 */
static void onBlePairingLockedAccept(void* /*userData*/) {
    requestUnlockForTransfer(onBlePairingUnlocked, nullptr);
}

/**
 * \brief Closes every modal before light sleep; an open pairing or message
 *        consent prompt is rejected.
 */
void closeModalsForSleep() {
    auto& stack = ViewStack::instance();
    while (stack.hasModal()) {
        if (stack.getModal() == s_pairingPrompt) {
            s_pairingPrompt->respond(false);
        } else if (!msgTransferUiRejectConsent()) {
            stack.hideModal();
        }
    }
}

/**
 * \brief Initializes App UI, builds all core views, and wires callbacks.
 * \param deps Hardware/service dependencies used by the UI runtime.
 */
void ui_init(const UiDeps& deps) {
    s_deps = deps;
    if (auto* gfx = static_cast<Gdey029T94*>(deps.display ? deps.display->getNativeHandle() : nullptr)) {
        TextCapture::instance().setTarget(static_cast<const Adafruit_GFX*>(gfx));
    }
    gfx_text_hook = &TextCapture::onText;
    gfx_fill_hook = &TextCapture::onFill;

    // Initialize I18n
    I18n::instance().init();
    loadListNav();
    feedbackPresenterInit();

    // A change of the translation table frees the strings earlier tr() calls
    // returned: cancel the exclusive owner (an open FIDO2 prompt is denied),
    // close every modal and every view above the main menu (nothing above the
    // unlocked screen without it), then refresh the labels of the persistent
    // menus, and load the keyboard maps of the layout settings (host and
    // external keyboards), which follow the language when set to Automatic.
    // A running onboarding continues with the step after its language step.
    I18n::instance().setOnLanguageChanged([]() {
        auto& stack = ViewStack::instance();
        const bool onboarding = onboardingInLanguageStep();
        stack.cancelExclusive();
        while (stack.hasModal()) stack.hideModal();
        bool menuOpen = false;
        for (uint8_t d = 0; d < stack.depth(); ++d) menuOpen = menuOpen || stack.at(d) == s_mainMenu;
        if (stack.current() != s_unlockedView) stack.popToAnchor(menuOpen ? static_cast<IView*>(s_mainMenu) : s_unlockedView);
        ui_rebuild_menus();
        LayoutSetting::applyAll();
        if (onboarding) resumeOnboardingAfterLanguage();
    });

    // Create LockScreen
    s_lockScreen = new LockScreenView();
    s_lockScreen->init();

    if (s_deps.keypad) {
        s_deps.keypad->setLongPressEnabled(true, 800);
        s_deps.keypad->setPanicChordCallback([]() {
            s_antiBlockLockRequested.store(true, std::memory_order_relaxed);
        });
        // Runs on the keypad task; the bus queue hands the release to the UI task.
        // The release of a key held while keys are ignored stays with the system.
        s_deps.keypad->setCallback([](hal::Key key, bool pressed) {
            if (pressed || ViewStack::instance().keysIgnored()) return;
            if (!core::EventBus::instance().publish(core::EventType::KEY_RELEASED,
                                                    static_cast<uint8_t>(key))) {
                LOG_W(TAG, "Event queue full, key release dropped");
            }
        });
    }

    // Load display texts from NVS
    {
        nvs_handle_t nvs;
        char buf[64];
        size_t len;

        if (nvs_open("display", NVS_READONLY, &nvs) == ESP_OK) {
            len = sizeof(buf);
            if (nvs_get_str(nvs, "name", buf, &len) == ESP_OK && len > 1) {
                s_lockScreen->setDisplayName(buf);
            } else {
                s_lockScreen->setDisplayName(ui::tr("core.default_name"));
            }

            len = sizeof(buf);
            if (nvs_get_str(nvs, "info", buf, &len) == ESP_OK && len > 1) {
                s_lockScreen->setInfo(buf);
            } else {
                s_lockScreen->setInfo(ui::tr("core.default_info"));
            }

            len = sizeof(buf);
            if (nvs_get_str(nvs, "info2", buf, &len) == ESP_OK && len > 1) {
                s_lockScreen->setInfo2(buf);
            }

            nvs_close(nvs);
        } else {
            s_lockScreen->setDisplayName(ui::tr("core.default_name"));
            s_lockScreen->setInfo(ui::tr("core.default_info"));
        }
    }

    s_lockScreen->setOnUnlock(onUnlockRequested);
    s_lockScreen->setPreRenderCallback([]() {
        if (s_deps.power) {
            s_deps.power->refresh();
        }
        updatePowerStatusIcons();
    });

    if (s_deps.power) {
        s_deps.power->setPreShipModeCallback([]() {
            if (s_lockScreen) {
                s_lockScreen->renderShipModeScreen();
            }
        });
    }

    if (!core::TropicSlotMap::instance().isValid()) {
        const char* msg = core::TropicSlotMap::instance().errorMessage();
        showToastAlertSticky(msg ? msg : "Slot map invalid");
    }

    // Set initial clock/date from RTC
    {
        time_t now = time(nullptr);
        struct tm* t = localtime(&now);
        if (t) {
            char buf[40];
            snprintf(buf, sizeof(buf), "%02d:%02d", t->tm_hour, t->tm_min);
            s_lockScreen->setClock(buf);
            snprintf(buf, sizeof(buf), "%02d.%02d.%04d", t->tm_mday, t->tm_mon + 1, t->tm_year + 1900);
            s_lockScreen->setDate(buf);
            s_lastMinute = t->tm_min;
        }
    }

    // Set initial battery/charging status
    if (s_deps.power) {
        s_lockScreen->setBatteryPercent(s_deps.power->getBatteryPercent());
        if (s_deps.power->getChargeStatus() == hal::ChargeStatus::FAST_CHARGE ||
            s_deps.power->getChargeStatus() == hal::ChargeStatus::PRE_CHARGE) {
            s_lockScreen->addStatusIcon(StatusIcon::CHARGING);
        }
        if (s_deps.power->isUsbConnected()) {
            s_lockScreen->addStatusIcon(StatusIcon::USB);
        }
        s_lastUsbConnected = s_deps.power->isUsbConnected();
        s_lastCharging = (s_deps.power->getChargeStatus() == hal::ChargeStatus::FAST_CHARGE ||
                          s_deps.power->getChargeStatus() == hal::ChargeStatus::PRE_CHARGE);
        s_chargingPublished = s_lastCharging;
    }

    // Create PinEntryView
    s_pinEntry = new PinEntryView();
    s_pinEntry->init(ui::tr("core.enter_pin"), 8, 3);
    s_pinEntry->setOnVerify(onPinVerify);
    s_pinEntry->setOnSuccess(onPinSuccess);
    s_pinEntry->setOnFactoryReset(onFactoryResetRequested);

    // Create Main Menu
    s_mainMenu = new ListView();
    s_mainMenu->setOnSelect(onMainMenuSelect);

    // Unlocked screen: above the lock screen, below the main menu
    s_unlockedView = new UnlockedView();
    s_unlockedView->setStatusBarSource(s_lockScreen);
    s_unlockedView->setOnOpenMenu(openMainMenu);
    s_unlockedView->setOnEditFavorite(showFavoritesEditorFromUnlocked);
    FavoritesStore::instance().load();

    // Build menus with module items
    rebuildMainMenu();
    rebuildToolsMenu();

    // Initialize settings handlers
    settings::init(s_deps.display, s_deps.sleep, s_lockScreen);

    // Language Menu - populated from the overlay files present (English only
    // until the plugins FAT is mounted and the overlay scan runs at boot).
    s_languageMenu = new ListView();
    rebuildLanguageMenu();

    // PIN Change View
    s_pinChangeView = new PinChangeView();
    s_pinChangeView->init(core::PinManager::BADGE_PIN_MIN, core::PinManager::BADGE_PIN_MAX);
    s_pinChangeView->setOnComplete(settings::onPinChangeComplete);

    // Duress / self-destruct PIN setup: same wizard, step 1 verifies the badge
    // PIN, steps 2-3 set the duress PIN (armed via onDuressPinSet).
    s_duressPinView = new PinChangeView();
    s_duressPinView->init(core::PinManager::BADGE_PIN_MIN, core::PinManager::BADGE_PIN_MAX);
    s_duressPinView->setTitle(ui::tr("core.set_duress_pin"));
    s_duressPinView->setChangeCallback(onDuressPinSet);
    s_duressPinView->setOnComplete(settings::onPinChangeComplete);

    // First badge PIN of a badge that is not provisioned: new PIN and
    // confirmation only, offered by the unlock request.
    s_pinSetupView = new PinChangeView();
    s_pinSetupView->setSetupMode(true);
    s_pinSetupView->init(core::PinManager::BADGE_PIN_MIN, core::PinManager::BADGE_PIN_MAX);
    s_pinSetupView->setTitle(ui::tr("core.set_pin"));
    s_pinSetupView->setChangeCallback(onInitialPinSet);
    s_pinSetupView->setOnComplete(onPinSetupComplete);

    // Initialize PinManager
    core::PinManager::instance().init();

    // Initialize SleepManager
    SleepManager::instance().init(s_deps.sleep, s_deps.power, s_lockScreen);

    AlarmService::instance().init(hal::getRtcInstance(), s_deps.sleep);

    // Push to ViewStack
    ViewStack::instance().push(s_lockScreen);
    ViewStack::instance().setLockQuery([]() { return core::ModuleRegistry::instance().isLocked(); });

    // The lock screen is the root view: every return to it locks the badge.
    // The unlocked screen sits directly above it, so leaving the main menu
    // shows the unlocked screen and N there locks.
    // Locking closes the plugin UI: a non-background foreground plugin is
    // unloaded, a background plugin is demoted and keeps running headless.
    // Locking an unlocked badge ends every shell session; a manual lock also
    // ends the USB keep-unlocked mode.
    ViewStack::instance().setOnRootReached(lockBadge);

    // Configure inactivity timeout
    ViewStack::instance().setInactivityTimeout(onInactivityTimeout, INACTIVITY_TIMEOUT_MS);

    // Subscribe to module error events
    core::EventBus::instance().subscribe(onModuleErrorEvent,
                                         core::EventBus::eventMask(core::EventType::MODULE_ERROR));

    // Central pairing prompt: the request arrives on the nimble_host task and is
    // deferred to the main task for UI work.
    if (!s_blePendingMutex) {
        s_blePendingMutex = xSemaphoreCreateMutex();
    }
    core::EventBus::instance().subscribe(onBlePairingRequestEvent,
                                         core::EventBus::eventMask(core::EventType::BLE_PAIRING_REQUEST));
    if (auto* ble = hal::getBluetoothControllerInstance()) {
        ble->addNumericComparisonCallback(onBleNumericComparison);
        ble->setPasskeyCallback(onBlePasskeyDisplay);
        ble->setAuthCompleteCallback(onBleAuthComplete);
    }

    // BLE client devices (external keyboards and further classes): registry and listeners.
    bleclient::BleClientManager::instance().init();

    // Badge-to-badge message transfer: consent prompt, peer picker, progress.
    msgTransferUiInit();

    // Serial callbacks
    registerBackupSerialCommand();
    registerAlarmSerialCommand();
    if (!registerBluetoothSerialCommand()) LOG_W(TAG, "BLE serial command not registered");
    if (!registerBeaconSerialCommand()) LOG_W(TAG, "BEACON serial command not registered");
    if (!registerFavoritesSerialCommand()) LOG_W(TAG, "FAV serial command not registered");
    serial::SerialCmd::setTextCallback([](const char* field, const char* value) {
        if (!s_lockScreen) return;
        // Serial text arrives already as CP437 (matches T9 and the display
        // pipeline), so it is stored verbatim.
        if (strcmp(field, "name") == 0) {
            s_lockScreen->setDisplayName(value);
        } else if (strcmp(field, "info") == 0) {
            s_lockScreen->setInfo(value);
        } else if (strcmp(field, "info2") == 0) {
            s_lockScreen->setInfo2(value);
        } else {
            return;
        }
        if (!settings::saveDisplayField(field, value)) showToastError(ui::tr("core.failed"));
    });

    serial::SerialCmd::setTimeCallback([]() {
        if (!s_lockScreen) return;
        time_t now = time(nullptr);
        struct tm* tm = localtime(&now);
        if (tm) {
            char buf[32];
            snprintf(buf, sizeof(buf), "%02d:%02d", tm->tm_hour, tm->tm_min);
            s_lockScreen->setClock(buf);
            snprintf(buf, sizeof(buf), "%02d.%02d.%d", tm->tm_mday, tm->tm_mon + 1, tm->tm_year + 1900);
            s_lockScreen->setDate(buf);
        }
    });
}

/**
 * \brief Refreshes module-backed menus once module startup is complete.
 */
void ui_on_modules_ready() {
    cardConfigModulesReady();
    rebuildToolsMenu();
    rebuildMainMenu();
}

/**
 * \brief Shows the boot notices once the language overlay is loaded: after a
 *        power-on reset, an info toast that stays until Y or N when the
 *        secure element recommends a firmware update.
 */
void ui_on_system_ready() {
    if (cdc::plugin_manager::PluginStorage::emptiedByMount()) {
        showToastAlertSticky(ui::tr("core.storage_enlarged"));
        return;
    }
    if (esp_reset_reason() != ESP_RST_POWERON) return;
    auto* se = s_deps.secureElement;
    uint8_t riscvVer[4] = {0};
    uint8_t spectVer[4] = {0};
    if (!se || !se->fwUpdateRecommended() || !se->getFwVersion(riscvVer, spectVer)) return;
    constexpr size_t kToastTextLen = 64;  // ToastView keeps 63 characters
    char msg[kToastTextLen];
    snprintf(msg, sizeof(msg), "TROPIC01 FW %u.%u.%u\n%s",
             riscvVer[3], riscvVer[2], riscvVer[1], ui::tr("core.hw_update_recommended"));
    showToastInfo(msg, 0);
}

/**
 * \brief Rebuilds dynamic UI menus.
 *
 * Re-runs all `tr()` lookups for the settings, USB, main, tools and Bluetooth menus and
 * the PIN entry title so that label pointers reflect the currently active i18n overlay. Must be called
 * after the overlay has been (re)loaded.
 */
void ui_rebuild_menus() {
    rebuildMenuLabels();
}

/**
 * \brief Puts the badge into a quiet pre-reset state.
 *
 * Replaces lock-screen text with a clear "BOOTLOADER MODE" banner, cancels
 * the exclusive owner of the view stack (an open FIDO2 prompt is denied),
 * drops any open views/modals, forces a full EPD refresh and switches the
 * backlight off. The follow-up download-boot reset is triggered by the
 * caller from a separate worker task.
 */
void prepareForBootloaderReset() {
    if (s_lockScreen) {
        s_lockScreen->setDisplayName("BOOTLOADER MODE");
        s_lockScreen->setInfo("Awaiting flash...");
        s_lockScreen->setInfo2("RESET or esptool resumes");
        s_lockScreen->hideImage();
    }

    auto& stack = ViewStack::instance();
    stack.cancelExclusive();
    while (stack.hasModal()) {
        stack.hideModal();
    }
    stack.popToRoot();

    if (s_lockScreen) {
        s_lockScreen->finishLockAnimation();
        s_lockScreen->render(false);
        if (s_deps.display) {
            s_deps.display->flushSync(hal::RefreshMode::FULL);
            // Defensive wait in case the driver returns from flushSync()
            // before the panel busy line has fully deasserted.
            for (int i = 0; i < 50 && s_deps.display->isBusy(); ++i) {
                vTaskDelay(pdMS_TO_TICKS(20));
            }
            s_deps.display->backlightOff();
        }
    }
}

/**
 * \brief Main UI tick: input processing, timeouts, status updates, and rendering.
 * \param nowMs Monotonic time in milliseconds at the start of the tick; the
 *        tick reads the clock again after input and module processing, for
 *        the view ticks and the inactivity checks.
 */
void ui_process(uint32_t nowMs) {
    // Rescue chord (N+Y) requested an anti-block lock: bypass the current view
    // entirely and force a clean locked state before any key dispatch.
    if (s_antiBlockLockRequested.exchange(false, std::memory_order_relaxed)) {
        performAntiBlockLock();
    }

    AlarmService::instance().poll(nowMs);

    core::UsbKeepUnlocked::instance().tick(nowMs);
    serviceBatteryPolicy(nowMs);
    serviceChargingEvent();
    serviceTimerTick(nowMs);

    // The key lock acts on the lock screen only.
    if (s_deps.keypad) s_deps.keypad->setKeyLockArmed(lockScreenTakesKeys());

    // External keyboard first: keys typed before a prompt appeared are dropped
    // while the prompt ignores keys, before the keypad drain ends that state.
    processKeyboardInput(nowMs);

    // Keypad input: short and long presses in the order the keypad detected them.
    // While a feedback report waits for display, keys are dropped like keys on
    // its toast, unless a frame animation holds the report back.
    if (s_deps.keypad && !ViewStack::instance().drainIgnoredKeys(*s_deps.keypad)) {
        const hal::KeyEvent event = s_deps.keypad->getNextEvent();
        if (event.key != hal::Key::KEY_NONE) {
            char keyChar = static_cast<char>(event.key);
            if (feedbackDropsKey(feedbackReportWaiting(),
                                 ViewStack::instance().exclusiveOwner() != nullptr,
                                 FrameSequencer::anyRunning(),
                                 event.longPress, keyChar)) {
                ViewStack::instance().resetInactivityTimer();
            } else if (event.longPress) {
                dispatchLongPress(keyChar);
            } else {
                ViewStack::instance().dispatchKey(keyChar);
            }
            SleepManager::instance().resetTimer(nowMs);
            s_autoLockDue = false;
        }
    }

    settings::processPendingBadgeText();
    msgTransferUiProcess(nowMs);
    triggerAlertProcess();
    cardConfigProcess(nowMs);
    bluetoothMenuProcess(nowMs);
    wifiMenuProcess(nowMs);
#if FEATURE_AGENT_DEBUG
    onboardingDebugProcess();
#endif
    bleclient::BleClientManager::instance().tick(nowMs);
    feedbackPresenterTick(nowMs);
    cdc::plugin_manager::PluginManager::instance().processMainTask();

    nowMs = static_cast<uint32_t>(esp_timer_get_time() / 1000ULL);
    ViewStack::instance().dispatchTick(nowMs);
    if (ViewStack::instance().depth() > 1) {
        ViewStack::instance().checkInactivity(nowMs);
        applyDeferredAutoLock();
    } else {
        // The auto-lock time counts from leaving the lock screen.
        ViewStack::instance().resetInactivityTimer();
        s_autoLockDue = false;
        // On lock screen: check for light sleep
        SleepManager::instance().checkLockScreenSleep(nowMs);
    }

    // Status bar, clock and auto-lock countdown of the shown lock or unlocked
    // screen, updated after this pass's input so a revealed screen draws once.
    updateStatusBar();
    updateUnlockedView(nowMs);

    // Render if needed
    if (ViewStack::instance().needsRender()) {
        ViewStack::instance().render();
    }
}

} // namespace cdc::ui
