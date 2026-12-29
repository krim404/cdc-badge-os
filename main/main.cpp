/**
 * CDC Badge OS
 * Boot sequence (app_main) and the cooperative main loop.
 */

#include <stdio.h>
#include <iterator>
#include <time.h>
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "cdc_hal/WakeCause.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include "cdc_log.h"

#include "cdc_core/ServiceRegistry.h"
#include "plugin_manager/PluginManager.h"
#include "plugin_manager/PluginSerialCommands.h"
#include "plugin_manager/GpioSerialCommands.h"
#include "cdc_ui/I18n.h"
#include "cdc_core/EventBus.h"
#include "cdc_core/ModuleRegistry.h"
#include "cdc_core/SystemLock.h"
#include "cdc_core/TropicStorage.h"
#include "cdc_core/AttestationKeyService.h"
#include "cdc_core/feature_flags.h"
#include "cdc_core/BatteryPolicy.h"
#include "cdc_core/KeyStore.h"
#include "cdc_core/PinManager.h"
#include "cdc_core/FactoryReset.h"
#include "cdc_core/MainWatchdog.h"
#include "modules_init.gen.h"  // Auto-generated module registrations
#include "usb_badge/usb_cdc.h"
#include "cdc_core/UsbManager.h"
#include "cdc_core/UsbServiceManager.h"
#include "cdc_scard/scard_usb.h"
#include "serial_cmd/SerialCmd.h"
#if FEATURE_AGENT_DEBUG
#include "agent_debug/AgentDebug.h"
#endif
#include "cdc_hal/IDisplay.h"
#include "cdc_hal/II2cBus.h"
#include "cdc_hal/IKeypad.h"
#include "cdc_hal/IPowerManager.h"
#include "cdc_hal/ISecureElement.h"
#include "cdc_hal/ISleepController.h"
#include "cdc_hal/IWifiController.h"
#include "cdc_hal/IBluetoothController.h"
#include "cdc_hal/hw_config.h"
#include "cdc_hal/IRtc.h"
#include "cdc_hal/PowerScaling.h"
#include "cdc_os_ui/AppUi.h"
#include "cdc_os_ui/WifiHandlers.h"
#include "cdc_msg/MessageTransfer.h"
#include "driver/rtc_io.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"

static const char* TAG = "BOOT";

#if FEATURE_AGENT_DEBUG
#define BOOT_STAGE(name) cdc::agent_debug::bootStage(name)
#else
#define BOOT_STAGE(name) ((void)0)
#endif

using namespace cdc::core;

/** \brief Cached HAL/service singleton pointers used during boot sequence. */
static cdc::hal::II2cBus* s_i2cBus = nullptr;
static cdc::hal::IKeypad* s_keypad = nullptr;
static cdc::hal::IPowerManager* s_powerManager = nullptr;
static cdc::hal::ISecureElement* s_secureElement = nullptr;
static cdc::hal::ISleepController* s_sleepController = nullptr;
static cdc::hal::IDisplay* s_display = nullptr;
static cdc::core::AttestationKeyService s_attestationService;
static esp_sleep_wakeup_cause_t s_wakeupCause = ESP_SLEEP_WAKEUP_UNDEFINED;

/** \brief First failed boot step before the display; the boot splash names it. */
static const char* s_bootFault = nullptr;

/** \brief Charger init attempts at boot and the pause between two of them. */
static constexpr int kChargerInitAttempts = 3;
static constexpr uint32_t kChargerInitRetryMs = 200;

/** \brief Buffer for the boot splash subtitle naming a failed step. */
static constexpr size_t kSplashFaultLen = 32;

/** \brief Line pitch of the size-1 text on the lockdown screen, in pixels. */
static constexpr int16_t kLineHeight = 14;

/** \brief Lockdown screen footer for reasons a power cycle can clear. */
static constexpr const char* kPowerCycleLines[] = {"Power cycle to recover"};

/**
 * \brief Translation keys of the lockdown screen footer for a secure-element
 *        alarm: the chip leaves alarm mode only when its supply is cut, which
 *        neither RESET nor deep sleep does (TROPIC01 VCC is on +3.3 V).
 */
static constexpr const char* kAlarmRecoveryKeys[] = {
    "core.lockdown_alarm_recovery_1",
    "core.lockdown_alarm_recovery_2",
    "core.lockdown_alarm_recovery_3",
};

/** \brief initUi() ran, so the translation tables are loaded. */
static bool s_uiReady = false;

/**
 * \brief Loads the translation tables for the lockdown screen when the UI has
 *        not done it yet. Without the mounted plugins FAT only the compiled-in
 *        languages are available; the others show English.
 */
static void loadTranslationsForLockdown() {
    if (s_uiReady) {
        return;
    }
    auto& i18n = cdc::ui::I18n::instance();
    i18n.init();
    if (!i18n.loadOverlay()) {
        LOG_W(TAG, "Language overlay file not loaded");
    }
}

/**
 * \brief Lockdown screen footer for an unreadable NVS: nothing is erased, the
 *        owner backs up the flash and repairs by hand (security/caveats docs).
 */
static constexpr const char* kNvsRepairLines[] = {
    "Data kept. Back up flash before repair:",
    "hold FLASH, tap RESET, esptool read-flash",
    "Steps: docs, Security > Beta status",
};

/**
 * \brief Draws a modal-style system-lockdown halt screen before deep sleep.
 * \param reason Reason captured by \ref SystemLock.
 * \param detail Optional detail string captured by \ref SystemLock.
 */
static void lockdownShutdownHandler(cdc::core::LockdownReason reason,
                                    const char* detail) {
    const char* reasonText = SystemLock::reasonText(reason);

    LOG_E(TAG, "SYSTEM LOCKDOWN: %s%s%s", reasonText,
          detail ? " - " : "", detail ? detail : "");

    if (!s_display) {
        return;
    }

    const int16_t w = static_cast<int16_t>(s_display->getWidth());
    const int16_t h = static_cast<int16_t>(s_display->getHeight());
    constexpr int16_t kMargin = 8;
    const int16_t modalX = kMargin;
    const int16_t modalY = kMargin;
    const int16_t modalW = static_cast<int16_t>(w - 2 * kMargin);
    const int16_t modalH = static_cast<int16_t>(h - 2 * kMargin);

    s_display->clear();
    s_display->fillRect(modalX, modalY, modalW, modalH, 0xFFFF);
    s_display->drawRect(modalX, modalY, modalW, modalH, 0x0000);
    s_display->drawRect(modalX + 1, modalY + 1,
                        static_cast<int16_t>(modalW - 2),
                        static_cast<int16_t>(modalH - 2), 0x0000);

    constexpr int16_t kHeaderHeight = 18;
    s_display->fillRect(static_cast<int16_t>(modalX + 2),
                        static_cast<int16_t>(modalY + 2),
                        static_cast<int16_t>(modalW - 4),
                        kHeaderHeight, 0x0000);
    s_display->setTextColor(0xFFFF);
    s_display->setTextSize(2);
    s_display->setCursor(static_cast<int16_t>(modalX + 12),
                         static_cast<int16_t>(modalY + 4));
    s_display->print("SYSTEM LOCKED");

    s_display->setTextColor(0x0000);
    s_display->setTextSize(1);

    int16_t cursorY = static_cast<int16_t>(modalY + kHeaderHeight + 12);
    s_display->setCursor(static_cast<int16_t>(modalX + 10), cursorY);
    s_display->print(reasonText);

    if (detail && *detail) {
        cursorY = static_cast<int16_t>(cursorY + kLineHeight);
        s_display->setCursor(static_cast<int16_t>(modalX + 10), cursorY);
        s_display->printf("Detail: %s", detail);
    }

    const char* alarmLines[std::size(kAlarmRecoveryKeys)] = {};
    const char* const* footer = kPowerCycleLines;
    size_t footerLines = std::size(kPowerCycleLines);
    if (reason == cdc::core::LockdownReason::NVS_UNREADABLE) {
        footer = kNvsRepairLines;
        footerLines = std::size(kNvsRepairLines);
    } else if (reason == cdc::core::LockdownReason::TR01_ALARM_MODE) {
        loadTranslationsForLockdown();
        for (size_t i = 0; i < std::size(kAlarmRecoveryKeys); ++i) {
            alarmLines[i] = cdc::ui::tr(kAlarmRecoveryKeys[i]);
        }
        footer = alarmLines;
        footerLines = std::size(alarmLines);
    }
    cursorY = static_cast<int16_t>(modalY + modalH - kLineHeight * footerLines);
    for (size_t i = 0; i < footerLines; ++i) {
        s_display->setCursor(static_cast<int16_t>(modalX + 10), cursorY);
        s_display->print(footer[i]);
        cursorY = static_cast<int16_t>(cursorY + kLineHeight);
    }

    s_display->flushSync(cdc::hal::RefreshMode::FULL);
}

/**
 * \brief Logs a failed boot step and keeps the first one for the boot splash.
 * \param step Short name of the step, shown as "<step> failed".
 */
static void reportBootFault(const char* step) {
    LOG_E(TAG, "%s init failed!", step);
    if (!s_bootFault) {
        s_bootFault = step;
    }
}

/**
 * \brief Latches the lockdown for a failed boot step the stored data depends on.
 * \param step Lockdown detail naming the step.
 */
static void lockdownBootStep(const char* step) {
    SystemLock::instance().triggerLockdown(LockdownReason::BOOT_STEP_FAILED, step);
}

/**
 * \brief Stage 0: initializes NVS flash storage. Any error latches the
 *        lockdown; NVS is never erased here.
 * \return `true` on success.
 */
static bool initNvs() {
    const esp_err_t ret = nvs_flash_init();
    if (ret != ESP_OK) {
        LOG_E(TAG, "nvs_flash_init failed: %s", esp_err_to_name(ret));
        SystemLock::instance().triggerLockdown(LockdownReason::NVS_UNREADABLE,
                                               esp_err_to_name(ret));
    }
    return ret == ESP_OK;
}

/**
 * \brief Runs the flash part of the full wipe (\ref cdc::core::wipeFlashData)
 *        when the build-profile byte or the data level asks for it. An NVS
 *        fault and a failed flash wipe enter lockdown.
 *
 * \return `true` when the full wipe started and the TROPIC01 part
 *         (\ref cdc::core::finishFullWipe) must follow once its session is
 *         available.
 */
static bool wipeFlashIfRequired() {
    switch (cdc::core::checkWipeRequired(BUILD_PROFILE_BYTE, cdc::core::kMinDataLevel)) {
        case cdc::core::WipeCheck::NotRequired:
            return false;
        case cdc::core::WipeCheck::NvsFault:
            cdc::core::SystemLock::instance().triggerLockdown(
                cdc::core::LockdownReason::NVS_UNREADABLE, "boot_profile read failed");
            return false;
        case cdc::core::WipeCheck::Required:
            break;
    }
    if (cdc::core::wipeFlashData() != ESP_OK) {
        cdc::core::SystemLock::instance().triggerLockdown(
            cdc::core::LockdownReason::NVS_UNREADABLE, "flash wipe failed");
        return false;
    }
    return true;
}

/**
 * \brief Logs the lockdown stored before the last reset; the warning also
 *        reaches the error log.
 */
static void logLastLockdown() {
    LockdownRecord record;
    if (SystemLock::readLastLockdown(&record) == ESP_OK) {
        LOG_W(TAG, "Last lockdown: %s (%s)", SystemLock::reasonText(record.reason),
              record.detail[0] ? record.detail : "-");
    }
}

/**
 * \brief Halts the badge if a lockdown is latched; returns otherwise.
 *
 * Records the lockdown for the agent build, sets the safe charger input
 * limit, then runs the shutdown sequence (halt screen once
 * \ref initDisplay installed it, deep sleep without wake sources).
 */
static void enforceLockdown() {
    if (!SystemLock::instance().isLocked()) {
        return;
    }
#if FEATURE_AGENT_DEBUG
    cdc::agent_debug::onLockdown();
#endif
    if (s_powerManager) {
        s_powerManager->prepareForDeepSleep();
    }
    SystemLock::instance().enforceIfLocked();
}

/**
 * \brief Stage 1: brings up the event bus, prepares USB CDC and starts the
 *        logging subsystem.
 *
 * The TinyUSB stack starts in startApp(), unless CONFIG_USB_EARLY_DEBUG starts
 * it here. Until it runs, warnings and errors reach the USB console only
 * through the error log.
 * \return `true` if all core services initialized successfully.
 */
static bool initCoreServices() {
    if (!EventBus::instance().init()) {
        return false;  // Cannot log yet, USB not ready
    }

    if (!usb_cdc_init()) {
        return false;  // USB failed, no output channel available
    }

    log_init();

    LOG_I(TAG, "=================================");
    LOG_I(TAG, "CDC Badge OS v" APP_VERSION);
    LOG_I(TAG, "Open Hardware Security");
    LOG_I(TAG, "=================================");

    // USB attach/detach arrive from the TinyUSB task via the queued EventBus and
    // reach the charger input limit and the module lifecycle hooks from the main loop.
    const uint8_t connectId = EventBus::instance().subscribe(
        [](const Event&) {
            if (s_powerManager) s_powerManager->notifyUsbHostEnumerated();
            ModuleRegistry::instance().dispatchUsbConnect();
        },
        EventBus::eventMask(EventType::POWER_USB_CONNECTED));
    const uint8_t disconnectId = EventBus::instance().subscribe(
        [](const Event&) { ModuleRegistry::instance().dispatchUsbDisconnect(); },
        EventBus::eventMask(EventType::POWER_USB_DISCONNECTED));
    if (connectId == 0 || disconnectId == 0) {
        LOG_E(TAG, "USB attach/detach subscription failed");
    }

    LOG_I(TAG, "EventBus ready");
    LOG_I(TAG, "USB CDC prepared");
    LOG_I(TAG, "ServiceRegistry ready (capacity: %u)", ServiceRegistry::MAX_SERVICES);
    return true;
}

/**
 * \brief Initializes the RTC and warns when the system time has not been set.
 */
static void initRtc() {
    cdc::hal::IRtc* rtc = cdc::hal::getRtcInstance();
    if (!rtc || !rtc->init()) {
        reportBootFault("RTC");
        return;
    }
    if (!rtc->isTimeSet()) {
        LOG_W(TAG, "System time not set");
    }
}

/**
 * \brief Caches the wakeup cause and releases RTC GPIO when resuming from deep
 *        sleep so that subsequent I2C bus init can re-claim the IRQ pin.
 */
static void handleWakeupAndReleaseRtcGpio() {
    s_wakeupCause = cdc::hal::wakeCause();
    if (s_wakeupCause == ESP_SLEEP_WAKEUP_EXT1) {
        LOG_D(TAG, "Woke from deep sleep, deinit RTC GPIO");
        const esp_err_t err = rtc_gpio_deinit(EXP_IRQ_PIN);
        if (err != ESP_OK) {
            LOG_E(TAG, "RTC GPIO deinit failed: %s", esp_err_to_name(err));
        }
    }
}

/**
 * \brief Brings up the I2C bus shared by the on-board peripherals.
 */
static void initI2cBus() {
    LOG_I(TAG, "Initializing I2C bus...");
    s_i2cBus = cdc::hal::getI2cBus0();
    if (s_i2cBus && s_i2cBus->init()) {
        LOG_I(TAG, "I2C bus ready");
    } else {
        reportBootFault("I2C bus");
    }
}

/**
 * \brief Initializes the BQ25895 power manager, up to kChargerInitAttempts
 *        times, and reports current battery state to the log.
 */
static void initPowerManager() {
    LOG_I(TAG, "Initializing Power Management...");
    s_powerManager = cdc::hal::getPowerManagerInstance();
    for (int attempt = 1; s_powerManager && attempt <= kChargerInitAttempts; ++attempt) {
        if (s_powerManager->init() && s_powerManager->start()) {
            LOG_I(TAG, "Power Management ready (BQ25895)");
            LOG_I(TAG, "Battery: %d%% (%dmV)", s_powerManager->getBatteryPercent(),
                  s_powerManager->getBatteryVoltage());
            return;
        }
        if (attempt < kChargerInitAttempts) {
            vTaskDelay(pdMS_TO_TICKS(kChargerInitRetryMs));
        }
    }
    reportBootFault("Charger");
}

/**
 * \brief Initializes the sleep controller which manages light/deep sleep.
 */
static void initSleepController() {
    LOG_I(TAG, "Initializing Sleep Controller...");
    s_sleepController = cdc::hal::getSleepControllerInstance();
    if (s_sleepController && s_sleepController->init() && s_sleepController->start()) {
        LOG_I(TAG, "Sleep Controller ready (interval: %lus)",
              (unsigned long)s_sleepController->getLightSleepInterval());
    } else {
        reportBootFault("Sleep");
        return;
    }
    // Light sleep stops the main loop and the esp_timer check; the sleep
    // backstop covers it. The pause starts last before and ends first after.
    constexpr uint8_t kLastPriority = 255;
    constexpr uint8_t kFirstPriority = 0;
    if (!s_sleepController->registerPreSleepCallback(
            {"main_wdt", [](void*) { mainWatchdogPause(); }, nullptr, kLastPriority}) ||
        !s_sleepController->registerWakeupCallback(
            {"main_wdt", [](void*) { mainWatchdogResume(); }, nullptr, kFirstPriority})) {
        LOG_E(TAG, "Main watchdog sleep callbacks not registered");
    }
}

/**
 * \brief Initializes the WiFi controller HAL singleton.
 */
static void initWifiController() {
    LOG_I(TAG, "Initializing WiFi Controller...");
    cdc::hal::IWifiController* wifiController = cdc::hal::getWifiControllerInstance();
    if (wifiController && wifiController->init() && wifiController->start()) {
        LOG_I(TAG, "WiFi Controller ready");
    } else {
        reportBootFault("WiFi");
    }
}

/**
 * \brief Initializes the Bluetooth controller HAL singleton.
 */
static void initBluetoothController() {
    LOG_I(TAG, "Initializing Bluetooth Controller...");
    cdc::hal::IBluetoothController* btController = cdc::hal::getBluetoothControllerInstance();
    if (btController && btController->init() && btController->start()) {
        LOG_I(TAG, "Bluetooth Controller ready");
    } else {
        reportBootFault("Bluetooth");
    }
}

/**
 * \brief Initializes the keypad input scanner.
 */
static void initKeypad() {
    LOG_I(TAG, "Initializing Keypad...");
    s_keypad = cdc::hal::getKeypadInstance();
    if (s_keypad && s_keypad->init()) {
        LOG_I(TAG, "Keypad ready (12 keys)");
    } else {
        reportBootFault("Keypad");
    }
}

/**
 * \brief Initializes the TROPIC01 secure element and starts an active session.
 */
static void initSecureElement() {
    LOG_I(TAG, "Initializing Secure Element...");
    s_secureElement = cdc::hal::getSecureElementInstance();
    if (s_secureElement && s_secureElement->init() && s_secureElement->start()) {
        if (s_secureElement->sessionStart()) {
            LOG_I(TAG, "Secure Element ready (TROPIC01, session active)");
        } else {
            LOG_W(TAG, "Secure Element initialized but session start failed");
        }
    } else {
        reportBootFault("Secure element");
    }
}

/**
 * \brief Starts frequency scaling and configures the charger before anything
 *        slow runs at boot.
 *
 * Frequency scaling starts before any driver installs. Wakeup-cause handling
 * is performed next so that the RTC GPIO is released before the I2C bus comes
 * up. Runs before the USB console is up: its warnings and errors reach the USB
 * console only through the error log.
 */
static void initPowerPath() {
    if (!cdc::hal::powerScalingInit()) {
        LOG_E(TAG, "Frequency scaling unavailable, CPU stays at its maximum frequency");
    }
    handleWakeupAndReleaseRtcGpio();
    initI2cBus();
    initPowerManager();
}

/**
 * \brief Stops a boot on battery at the CRITICAL or EMPTY level before the
 *        display, the radios and the secure element draw current.
 *
 * Feeds FEATURE_BATTERY_CONFIRM_SAMPLES samples to a fresh battery policy.
 * EMPTY disconnects the battery; CRITICAL, and EMPTY if the charger refuses,
 * enters deep sleep with key wakeup only. The display keeps its content.
 * Requires \ref initPowerPath.
 */
static void stopBootOnLowBattery() {
    if (!s_powerManager || s_powerManager->getState() != ServiceState::STARTED) return;
    BatteryPolicy policy;
    BatteryLevel level = BatteryLevel::NORMAL;
    for (int i = 0; i < FEATURE_BATTERY_CONFIRM_SAMPLES; ++i) {
        level = policy.update(s_powerManager->getBatteryVoltage(), s_powerManager->isUsbConnected());
    }
    if (level < BatteryLevel::CRITICAL) return;

    LOG_W(TAG, "Battery %s at boot, stopping", level == BatteryLevel::EMPTY ? "empty" : "critical");
#if FEATURE_AGENT_DEBUG
    cdc::agent_debug::onBootSleep();
#endif
    if (level == BatteryLevel::EMPTY) s_powerManager->disconnectBattery();
    cdc::hal::getSleepControllerInstance()->enterDeepSleep(false);
}

/**
 * \brief Brings up the remaining hardware peripherals in dependency order.
 *
 * Combines sleep controller, radios, keypad and the secure element. Requires
 * \ref initPowerPath.
 */
static void initHardware() {
    initSleepController();
    initWifiController();
    initBluetoothController();
    initKeypad();
    initSecureElement();
}

/**
 * \brief Starts the attestation-key service and registers it with the global
 *        ServiceRegistry.
 * \return `true` if the service runs and is registered, also while the key is
 *         missing, of another curve or not yet readable.
 */
static bool initAttestationService() {
    s_attestationService.setSecureElement(s_secureElement);
    return s_attestationService.init() && s_attestationService.start() &&
           ServiceRegistry::instance().registerService("attestation_key", &s_attestationService);
}

/**
 * \brief Starts the TROPIC01 storage cache service and registers it.
 * \return `true` if the service runs and is registered.
 */
static bool initTropicStorage() {
    auto& tropicStorage = cdc::core::TropicStorage::instance();
    tropicStorage.setSecureElement(s_secureElement);
    if (!tropicStorage.init() || !tropicStorage.start() ||
        !ServiceRegistry::instance().registerService("tropic_storage", &tropicStorage)) {
        return false;
    }
    LOG_I(TAG, "TropicStorage cache ready");
    return true;
}

/**
 * \brief Initializes the serial command processor over USB CDC.
 */
static void initSerialCommandInterface() {
    cdc::serial::SerialCmd::init();
#if FEATURE_AGENT_DEBUG
    cdc::agent_debug::registerAgentDebugCommands();
#endif
    LOG_I(TAG, "Serial Command Interface ready");
}

/**
 * \brief Initializes the badge-to-badge message transfer service.
 *
 * Must run before modules so they can register handlers in their initializers.
 * Honors the persisted beacon and beacon search preferences (auto-enables
 * BLE when one is on).
 */
static void initMessageTransfer() {
    auto& msg = cdc::msg::MessageTransfer::instance();
    if (!msg.init() || !msg.start() || !ServiceRegistry::instance().registerService("msg", &msg)) {
        LOG_E(TAG, "Message transfer service init failed");
        return;
    }
    LOG_I(TAG, "Message transfer service ready");
}

/**
 * \brief CCID service callbacks bridging the cdc_scard gate into the registry.
 */
static bool ccidServiceEnable() {
    return scard_usb_set_enabled(true);
}

static void ccidServiceDisable() {
    scard_usb_set_enabled(false);
}

static cdc::core::UsbServiceState ccidServiceState() {
    using cdc::core::UsbServiceState;
    if (!scard_usb_enabled()) return UsbServiceState::Off;
    if (!scard_usb_in_use()) return UsbServiceState::Unavailable;
    if (cdc::core::UsbManager::instance().isInterfaceSuspended(cdc::core::UsbHidInterface::Ccid)) {
        return UsbServiceState::Suspended;
    }
    return UsbServiceState::On;
}

/**
 * \brief Initializes the USB service registry and its core services.
 *
 * Must run before module initializers so persisted-off states (CDC gate,
 * CCID gate) are applied before any module touches the USB descriptor.
 * Without CONFIG_USB_EARLY_DEBUG the TinyUSB stack is not started yet, so these
 * and the module registrations are descriptor-only changes and boot ends with
 * a single enumeration in startApp(). With it, every change re-enumerates.
 */
static void initUsbServices() {
    auto& mgr = cdc::core::UsbServiceManager::instance();
    mgr.init();

    cdc::core::UsbServiceDesc ccid = {};
    ccid.id = "ccid";
    ccid.labelKey = "core.usbsvc_ccid";
    ccid.cost = {1, 1};
    ccid.enable = ccidServiceEnable;
    ccid.disable = ccidServiceDisable;
    ccid.getState = ccidServiceState;
    if (!mgr.registerService(ccid)) {
        LOG_E(TAG, "CCID USB service registration failed");
    }
    cdc::ui::cardConfigInit();

    LOG_I(TAG, "USB service manager ready");
}

/**
 * \brief Brings up high-level OS services that depend on hardware being ready.
 *
 * A failed attestation-key or TROPIC01 storage service latches the lockdown
 * and ends the stage.
 */
static void initSystemServices() {
    BOOT_STAGE("attestation");
    if (!initAttestationService()) {
        lockdownBootStep("attestation_key");
        return;
    }
    BOOT_STAGE("tropic_storage");
    if (!initTropicStorage()) {
        lockdownBootStep("tropic_storage");
        return;
    }
    BOOT_STAGE("msg_transfer");
    initMessageTransfer();
    BOOT_STAGE("serial");
    initSerialCommandInterface();
    BOOT_STAGE("usb_services");
    initUsbServices();
}

/**
 * \brief Initializes the e-paper display and shows a boot splash.
 *
 * The splash names the first boot step that failed before it; otherwise the
 * wakeup cause cached during hardware init determines whether it announces a
 * regular boot, a key wakeup or a timer wakeup from deep sleep.
 */
static void initDisplay() {
    LOG_I(TAG, "Initializing Display...");
    s_display = cdc::hal::getDisplayInstance();
    if (s_display && s_display->init() && s_display->start()) {
        LOG_I(TAG, "Display ready (%ux%u)", s_display->getWidth(), s_display->getHeight());

        cdc::core::SystemLock::instance().setShutdownHandler(lockdownShutdownHandler);

        char fault[kSplashFaultLen];
        if (s_bootFault) {
            snprintf(fault, sizeof(fault), "%s failed", s_bootFault);
            s_display->showSplash(fault);
#if FEATURE_AGENT_DEBUG
        } else if (const char* prev = cdc::agent_debug::stuckBootStage()) {
            LOG_W(TAG, "Previous boot ended in step %s", prev);
            snprintf(fault, sizeof(fault), "prev: %s", prev);
            s_display->showSplash(fault);
#endif
        } else if (s_wakeupCause == ESP_SLEEP_WAKEUP_EXT1) {
            s_display->showSplash("Waking up...");
        } else if (s_wakeupCause == ESP_SLEEP_WAKEUP_TIMER) {
            s_display->showSplash("Timer wakeup...");
        } else {
            s_display->showSplash();
        }
        LOG_I(TAG, "Splash screen done");
    } else {
        reportBootFault("Display");
    }
}

/**
 * \brief Initializes the App UI layer with the previously prepared HAL deps.
 */
static void initUi() {
    LOG_I(TAG, "Initializing UI...");
    cdc::ui::UiDeps deps;
    deps.display = s_display;
    deps.keypad = s_keypad;
    deps.power = s_powerManager;
    deps.sleep = s_sleepController;
    deps.secureElement = s_secureElement;
    cdc::ui::ui_init(deps);
    s_uiReady = true;
}

/**
 * \brief Registers all auto-generated modules and runs their initializers.
 *
 * After modules are ready the UI menus are rebuilt to surface module-provided
 * entries.
 */
static void initModules() {
    modules_register_all();

    LOG_I(TAG, "Initializing modules...");
    cdc::core::ModuleRegistry::instance().runAllInitializers();

    cdc::ui::ui_on_modules_ready();
}

/**
 * \brief Brings up the plugin manager (WAMR runtime, vfat partition, plugin
 *        tick task, autoload plugins), registers the plugin and GPIO serial
 *        commands and loads the language overlay. The overlay loads also when
 *        the plugin manager fails; then only the compiled-in languages exist.
 */
static void initPluginSystem() {
    if (cdc::plugin_manager::PluginManager::instance().init()) {
        cdc::plugin_manager::registerPluginSerialCommands();
        cdc::plugin_manager::registerGpioSerialCommands();
    } else {
        LOG_W(TAG, "PluginManager init failed - plugins disabled");
    }

    // Scan the plugins FAT for available language files (fills the picker) and
    // load the persisted language's overlay. Fires the language-changed
    // callback registered in ui_init(), which rebuilds cached menu labels.
    if (!cdc::ui::I18n::instance().loadOverlay()) {
        LOG_W(TAG, "Language overlay file not loaded");
    }
}

/**
 * \brief Final startup step: starts the TinyUSB stack with the final interface
 *        set, so the host enumerates the badge once, and prints the banner.
 */
static void startApp() {
    BOOT_STAGE("usb_start");
    if (!usb_cdc_start()) {
        LOG_E(TAG, "USB start failed");
    }
    BOOT_STAGE("usb_started");

    LOG_I(TAG, "=================================");
    LOG_I(TAG, "System ready. Entering main loop.");
    LOG_I(TAG, "=================================");
}

/**
 * \brief Single iteration of the cooperative main loop.
 *
 * Feeds the main-task watchdog, drains the event bus, services the serial
 * console, ticks power management, advances the UI and dispatches a tick to
 * all modules.
 */
static void runMainLoopIteration() {
#if FEATURE_AGENT_DEBUG
    static bool s_firstPass = true;
#define LOOP_STAGE(name) do { if (s_firstPass) BOOT_STAGE(name); } while (0)
#else
#define LOOP_STAGE(name) ((void)0)
#endif
    LOOP_STAGE("ml_lockdown");
    mainWatchdogFeed();
    enforceLockdown();

    LOOP_STAGE("ml_events");
    EventBus::instance().process();
    cdc::core::PinManager::instance().checkAndResetExpiredLockout();
    LOOP_STAGE("ml_serial");
    cdc::serial::SerialCmd::process();

    LOOP_STAGE("ml_power");
    if (s_powerManager) {
        s_powerManager->update();
    }
    cdc::hal::powerScalingSetUsbPresent((s_powerManager && s_powerManager->isUsbConnected()) ||
                                        usb_host_enumerated());

    uint32_t nowMs = esp_timer_get_time() / 1000;
    LOOP_STAGE("ml_ui");
    cdc::ui::ui_process(nowMs);
    LOOP_STAGE("ml_wifi");
    cdc::ui::WifiHandlers::instance().poll();
    LOOP_STAGE("ml_attestation");
    s_attestationService.onTick(nowMs);
    LOOP_STAGE("ml_msg");
    cdc::msg::MessageTransfer::instance().tick(nowMs);

    LOOP_STAGE("ml_modules");
    cdc::core::ModuleRegistry::instance().dispatchTick(nowMs);
    LOOP_STAGE("ml_end");
#if FEATURE_AGENT_DEBUG
    s_firstPass = false;
#endif
#undef LOOP_STAGE

#if FEATURE_AGENT_DEBUG
    cdc::agent_debug::onMainLoop();
#endif

#if DEBUG_MODE
    static UBaseType_t s_minStackFree = 0xFFFFFFFFu;
    UBaseType_t stackFree = uxTaskGetStackHighWaterMark(nullptr);
    if (stackFree < s_minStackFree) {
        s_minStackFree = stackFree;
        LOG_I(TAG, "main stack low-water: %lu bytes", (unsigned long)stackFree);
    }
#endif

    vTaskDelay(pdMS_TO_TICKS(10));
}

/**
 * \brief Main firmware entry point.
 */
extern "C" void app_main(void)
{
#if FEATURE_AGENT_DEBUG
    cdc::agent_debug::bootGuardStart();
#endif

    // STAGE 0: Charger and the battery check, then NVS and the full wipe
    BOOT_STAGE("power");
    initPowerPath();
    stopBootOnLowBattery();
    BOOT_STAGE("nvs");
    const bool wipeStarted = initNvs() && wipeFlashIfRequired();

    // STAGE 1: Core Services
    BOOT_STAGE("core");
    if (!initCoreServices()) {
        // No log channel and no display available at this point: best-effort
        // ESP_LOG to UART0, delay to let any output flush, then reboot.
        ESP_LOGE(TAG, "Core service init failed, restarting in 5s");
        vTaskDelay(pdMS_TO_TICKS(5000));
        esp_restart();
    }
    logLastLockdown();
    mainWatchdogBoot();

    // STAGE 2: Time
    BOOT_STAGE("rtc");
    initRtc();

    // STAGE 3: Hardware Peripherals and Display. A lockdown latched up to
    // here halts with its screen before any service starts.
    BOOT_STAGE("hardware");
    initHardware();
    BOOT_STAGE("display");
    initDisplay();
    BOOT_STAGE("lockdown");
    enforceLockdown();

    // An incomplete full wipe halts in the lockdown; the next boot repeats it.
    if (wipeStarted
        && !cdc::core::finishFullWipe(cdc::hal::getSecureElementInstance(),
                                      BUILD_PROFILE_BYTE, cdc::core::kMinDataLevel)) {
        lockdownBootStep("full wipe incomplete");
        enforceLockdown();
    }

    // STAGE 4: System Services; a lockdown they latch halts here
    initSystemServices();
    enforceLockdown();

    // Needs room in the main NVS, which TropicStorage makes. Without the key
    // store its users stay off; the rest of the badge works.
    cdc::core::KeyStore::instance().init();

    // STAGE 5: UI
    BOOT_STAGE("ui");
    initUi();

    // STAGE 6: Modules
    BOOT_STAGE("modules");
    initModules();

    // WiFi configuration only; WiFi connects on demand.
    BOOT_STAGE("wifi_load");
    cdc::ui::WifiHandlers::instance().loadOnBoot();

    // STAGE 6b: Plugin system (WAMR + plugins partition)
    // From here on a boot that blocks ends in a restart, which skips the autoload.
    BOOT_STAGE("plugins");
    mainWatchdogStart();
    initPluginSystem();
    BOOT_STAGE("system_ready");
    cdc::ui::ui_on_system_ready();

    // All modules and plugins have now registered their GATT services and
    // advertising UUIDs. Release the BLE boot barrier so any deferred enable
    // brings the stack up once, committing every service together.
    if (auto* bt = cdc::hal::getBluetoothControllerInstance()) {
        bt->notifySystemReady();
    }

    // STAGE 7: Final startup
    BOOT_STAGE("start_app");
    startApp();

    // Main loop
    while (true) {
        runMainLoopIteration();
    }
}
