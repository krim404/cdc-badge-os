/**
 * \file
 * \brief Expert UI menus including module control and TROPIC maintenance actions.
 */

#include "AppUiInternal.h"
#include "cdc_os_ui/AppUi.h"
#include "cdc_os_ui/HardwareInfo.h"
#include "cdc_os_ui/FirmwareCheck.h"
#include "cdc_core/TropicStorage.h"
#include "cdc_core/UsbManager.h"
#include "cdc_core/EventBus.h"
#include "cdc_hal/IPowerManager.h"
#include "cdc_ui/A11ySetting.h"

#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "soc/rtc_cntl_reg.h"
#include "esp_attr.h"

#include <cstdio>
#include <cstring>
#include <iterator>

namespace cdc::ui {

/** \brief Expert menu sizing constants. */

static constexpr uint8_t MODULES_VIEW_MAX = 16;

// Forward declarations so the fixed-entry tables can name their handlers
// (defined later in this file; showModulesView comes from AppUiInternal.h).
static void runSystemTest();
static void runTropicCacheRebuild();
static void runTropicCacheCleanup();
static void enterShipModeMenu();
static void enterBootloaderMenu();

/// Fixed expert entries above (top) and below (bottom) the module entries.
static const ModuleMenu::Entry kExpertTop[] = {
    {"expert.hardware_info",  "core.hardware_info",  runSystemTest,      IconId::INFO},
    {"expert.firmware_check", "core.firmware_check", showFirmwareCheck,  IconId::INFO},
    {"expert.modules",        "core.modules",        showModulesView,    IconId::PLUGIN},
    {"expert.backup",         "core.backup",         showBackupMenu},
    {"expert.duress_pin",     "core.set_duress_pin", showDuressPinSetup, IconId::LOCK},
};
static const ModuleMenu::Entry kExpertBottom[] = {
    {"expert.tr01_cache_rebuild", "core.tr01_cache_rebuild", runTropicCacheRebuild},
    {"expert.tr01_cache_cleanup", "core.tr01_cache_cleanup", runTropicCacheCleanup},
    {"expert.shipping_mode",      "core.shipping_mode",      enterShipModeMenu},
    {"expert.bootloader",         "core.bootloader",         enterBootloaderMenu},
};

static ModuleMenu s_expertMenu("core.expert", core::MenuLocation::EXPERT_MENU,
                               kExpertTop, std::size(kExpertTop),
                               kExpertBottom, std::size(kExpertBottom));

/** \brief Static view pointer and item storage for the module list. */

static ListView* s_modulesView = nullptr;
static ListItem s_modulesItems[MODULES_VIEW_MAX];
EXT_RAM_BSS_ATTR static char s_moduleLabels[MODULES_VIEW_MAX][48];

/** \brief Rebuilds module status list view content. */
static void rebuildModulesView();

/**
 * \brief Retries failed module initialization after user confirmation.
 * \param userData Encoded module index.
 */
static void onModuleRetryConfirm(void* userData) {
    uint8_t index = static_cast<uint8_t>(reinterpret_cast<uintptr_t>(userData));
    auto& moduleReg = core::ModuleRegistry::instance();

    if (moduleReg.retryModule(index)) {
        showToastSuccess("OK", TOAST_DURATION_SHORT_MS);
    } else {
        const char* error = moduleReg.getModuleSlotError(index);
        showToastError(error ? error : ui::tr("core.failed"), TOAST_DURATION_MEDIUM_MS);
    }

    ui_rebuild_menus();
    s_expertMenu.rebuild();
    rebuildModulesView();
}

/**
 * \brief Handles module list selection for retry/toggle behavior.
 * \param index Selected module index.
 * \param userData Optional callback user data.
 */
static void onModuleSelect(uint16_t index, void* userData) {
    (void)userData;

    auto& moduleReg = core::ModuleRegistry::instance();
    if (index >= moduleReg.getModuleCount()) return;

    core::IModule* module = moduleReg.getModuleAt(index);
    if (!module) return;

    uint8_t idx = static_cast<uint8_t>(index);

    // If module has error, show retry dialog
    if (moduleReg.hasModuleSlotError(idx)) {
        const char* error = moduleReg.getModuleSlotError(idx);

        static char confirmMsg[128];
        snprintf(confirmMsg, sizeof(confirmMsg), "%s\n%s",
                 error ? error : ui::tr("core.module_error_generic"),
                 ui::tr("core.module_retry_prompt"));

        showConfirm(confirmMsg, onModuleRetryConfirm, nullptr,
                    ConfirmView::Icon::ERROR, reinterpret_cast<void*>(static_cast<uintptr_t>(idx)));
        return;
    }

    setModuleRunning(idx, !moduleReg.isModuleEnabled(idx));
    rebuildModulesView();
}

void setModuleRunning(uint8_t index, bool on) {
    auto& moduleReg = core::ModuleRegistry::instance();
    core::IModule* module = moduleReg.getModuleAt(index);
    if (!module) return;
    if (!on && ui::a11y::needsModule(module->getName())) {
        showToastError(ui::tr("core.ble_used_by_a11y"));
        return;
    }

    // Remember USB state before the switch
    bool needsReplugBefore = core::UsbManager::instance().needsReplug();

    const bool nowEnabled = (moduleReg.isModuleEnabled(index) == on)
                                ? on
                                : moduleReg.toggleModuleEnabled(index);

    if (nowEnabled) {
        if (!moduleReg.startModule(index)) {
            switch (moduleReg.classifyStartFailure(index)) {
                case core::ModuleStartFailure::SlotError:
                    showToastError(moduleReg.getModuleSlotError(index), TOAST_DURATION_MEDIUM_MS);
                    break;
                case core::ModuleStartFailure::UsbBudgetFull:
                    showToastError(ui::tr("core.usb_no_free_slot"), TOAST_DURATION_MEDIUM_MS);
                    break;
                case core::ModuleStartFailure::Generic:
                    showToastError(ui::tr("core.failed"), TOAST_DURATION_MEDIUM_MS);
                    break;
            }
        }
    } else {
        if (module->getState() == core::ServiceState::STARTED) {
            module->stop();
        }
    }

    // If USB config changed by THIS module switch, show sticky alert
    if (core::UsbManager::instance().newlyRequiresReplug(needsReplugBefore)) {
        showToastAlertSticky(ui::tr("core.usb_replug_required"));
    }

    ui_rebuild_menus();
    s_expertMenu.rebuild();
}

/**
 * \brief Rebuilds module list rows with current enabled/state/error markers.
 */
static void rebuildModulesView() {
    auto& moduleReg = core::ModuleRegistry::instance();
    uint8_t count = moduleReg.getModuleCount();

    if (count == 0) {
        s_modulesItems[0] = {"(none)", 0, false, nullptr};
        count = 1;
    } else {
        for (uint8_t i = 0; i < count && i < MODULES_VIEW_MAX; i++) {
            core::IModule* module = moduleReg.getModuleAt(i);
            if (module) {
                snprintf(s_moduleLabels[i], sizeof(s_moduleLabels[i]),
                         "%s %s", module->getName(),
                         moduleReg.getModuleStatusLabel(i));
                s_modulesItems[i] = {s_moduleLabels[i], 0, false, nullptr};
            }
        }
        if (count > MODULES_VIEW_MAX) count = MODULES_VIEW_MAX;
    }

    if (s_modulesView) {
        s_modulesView->init(ui::tr("core.modules"), s_modulesItems, count);
    }
}

/**
 * \brief Shows module management list view.
 */
void showModulesView() {
    if (!s_modulesView) {
        s_modulesView = new ListView();
    }

    rebuildModulesView();
    s_modulesView->setOnSelect(onModuleSelect);
    ViewStack::instance().push(s_modulesView);
}

/**
 * \brief Opens hardware information/system-test screen.
 */
static void runSystemTest() {
    showHardwareInfo();
}

/**
 * \brief Rebuilds cached TROPIC metadata and reports operation result.
 */
static void runTropicCacheRebuild() {
    showToastTask(ui::tr("core.task_working"), 0);
    bool ok = core::TropicStorage::instance().rebuild();
    ViewStack::instance().hideModal();
    if (ok) {
        showToastSuccess(ui::tr("core.ok"));
    } else {
        showToastError(ui::tr("core.failed"));
    }
}

/**
 * \brief Cleans cached TROPIC metadata and reports operation result.
 */
static void runTropicCacheCleanup() {
    showToastTask(ui::tr("core.task_working"), 0);
    bool ok = core::TropicStorage::instance().cleanup();
    ViewStack::instance().hideModal();
    if (ok) {
        showToastSuccess(ui::tr("core.ok"));
    } else {
        showToastError(ui::tr("core.failed"));
    }
}

/**
 * \brief Disconnects the battery (ship mode) after user confirmation.
 * \param userData Unused callback user data.
 */
static void onShipModeConfirm(void* /*userData*/) {
    auto* power = hal::getPowerManagerInstance();
    if (power) {
        power->enterShipMode();
    } else {
        showToastError(ui::tr("core.failed"), TOAST_DURATION_MEDIUM_MS);
    }
}

/** \brief Prompts to confirm ship-mode entry from the expert menu. */
static void enterShipModeMenu() {
    showConfirm(ui::tr("core.shipping_mode_q"), onShipModeConfirm, nullptr,
                ConfirmView::Icon::WARNING);
}

/** \brief Confirm callback: reboots into USB download mode. */
static void onBootloaderConfirm(void* /*userData*/) {
    rebootIntoBootloader();
}

/** \brief Prompts to confirm the reboot into USB download mode from the expert menu. */
static void enterBootloaderMenu() {
    showConfirm(ui::tr("core.bootloader_q"), onBootloaderConfirm, nullptr,
                ConfirmView::Icon::WARNING);
}

/**
 * \brief Shows expert menu and initial warning toast.
 */
void showExpertMenu() {
    // Duration 0: stays until the user dismisses it with Y/N, so the dismiss
    // key is consumed by the modal and never selects the first list entry.
    showToastInfo(ui::tr("core.expert_warning"), 0);
    s_expertMenu.show();
}

/**
 * \brief Worker that arms the download-boot bit and restarts.
 *
 * Waits 200 ms, sets `RTC_CNTL_FORCE_DOWNLOAD_BOOT` and calls
 * `esp_restart()`, whose shutdown handlers disconnect USB so the host sees
 * the ROM loader enumerate. The bit survives the software reset, so the ROM
 * bootloader enters USB download mode. A reset by the RESET button clears it,
 * and so does esptool's default `--after hard-reset` after flashing.
 */
[[noreturn]] static void bootloaderResetTask(void*) {
    vTaskDelay(pdMS_TO_TICKS(200));
    REG_WRITE(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
    esp_restart();
    while (true) { vTaskDelay(portMAX_DELAY); }
}

/**
 * \brief Reboots into USB download mode.
 *
 * Forces the UI to the lock screen with a "BOOTLOADER MODE" banner,
 * flushes the EPD and switches the backlight off (the lock-screen path is
 * the known-quiet rendering state), then spawns a dedicated worker that
 * arms the download-boot bit and restarts. The caller returns
 * immediately so any locks it holds are released before reset proceeds.
 */
void rebootIntoBootloader() {
    prepareForBootloaderReset();

    xTaskCreate(bootloaderResetTask, "btldr_reset", 4096, nullptr,
                configMAX_PRIORITIES - 1, nullptr);
}

/**
 * \brief Displays toast notification for module error events.
 * \param evt Event payload from module registry.
 */
void onModuleErrorEvent(const core::Event& evt) {
    if (evt.type != core::EventType::MODULE_ERROR) return;

    auto& moduleReg = core::ModuleRegistry::instance();
    uint8_t index = static_cast<uint8_t>(evt.data.value);

    if (index >= moduleReg.getModuleCount()) return;

    const char* error = moduleReg.getModuleSlotError(index);
    core::IModule* module = moduleReg.getModuleAt(index);
    const char* name = module ? module->getName() : "?";

    static char errMsg[96];
    snprintf(errMsg, sizeof(errMsg), "%s: %s", name, error ? error : "Fehler");

    showToastError(errMsg, TOAST_DURATION_LONG_MS);
}

} // namespace cdc::ui
