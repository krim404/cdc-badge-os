/**
 * \file
 * \brief BLE serial module wiring the NUS transport to the console hooks. The
 *        module state is the BLE serial switch: the service runs while the
 *        module runs.
 */

#include "mod_ble_serial/BleSerialModule.h"
#include "mod_ble_serial/BleUartService.h"
#include "cdc_core/ModuleRegistry.h"
#include "cdc_log.h"
#include "cdc_ui/A11ySetting.h"

static const char* TAG = "BLE_SERIAL";

namespace cdc::mod_ble_serial {

/** \brief Console hook bridge between shell I/O and BLE UART transport. */

/**
 * \brief Console output hook that forwards bytes to the BLE UART service.
 * \param data Pointer to output bytes.
 * \param len Number of bytes to forward.
 * \return void
 */
static void bleOutputHook(const char* data, size_t len) {
    auto& uart = BleUartService::instance();
    if (uart.isConnected() && uart.isInitialized()) {
        uart.send(reinterpret_cast<const uint8_t*>(data), len);
    }
}

/**
 * \brief Console input-available hook using BLE UART RX queue.
 * \return `true` when BLE serial has pending input.
 */
static bool bleInputAvailableHook() {
    auto& uart = BleUartService::instance();
    return uart.isConnected() && uart.available() > 0;
}

/**
 * \brief Console getchar hook reading one byte from BLE UART.
 * \return Character value or negative when unavailable.
 */
static int bleInputGetcharHook() {
    auto& uart = BleUartService::instance();
    return uart.getchar();
}

/**
 * \brief Speech output announcer: announcement lines to a secure TX
 *        subscriber that is not bound as console peer.
 * \param lines UTF-8 lines, each ending in CR LF.
 */
static void bleAnnouncer(const char* lines) {
    BleUartService::instance().announce(lines);
}

/**
 * \brief Registers BLE-backed console input/output hooks and the speech
 *        output announcer.
 */
void BleSerialModule::registerConsoleHooks() {
    console_register_output_hook(bleOutputHook);
    console_register_input_hook(bleInputAvailableHook, bleInputGetcharHook);
    ui::a11y::setBleAnnouncer(bleAnnouncer);
    LOG_I(TAG, "Console hooks registered");
}

/**
 * \brief Unregisters BLE-backed console hooks and the speech output announcer.
 */
void BleSerialModule::unregisterConsoleHooks() {
    ui::a11y::setBleAnnouncer(nullptr);
    console_register_output_hook(nullptr);
    console_register_input_hook(nullptr, nullptr);
    LOG_I(TAG, "Console hooks unregistered");
}

/** \brief BLE serial module lifecycle implementation. */

/**
 * \brief Returns singleton BLE serial module instance.
 * \return Module singleton reference.
 */
BleSerialModule& BleSerialModule::instance() {
    static BleSerialModule inst;
    return inst;
}

/**
 * \brief Initializes the BLE serial module.
 * \return `true` on successful initialization.
 */
bool BleSerialModule::init() {
    LOG_I(TAG, "Initializing BLE Serial module");
    state_ = core::ServiceState::INITIALIZED;
    return true;
}

/**
 * \brief Starts the module: registers the console service and hooks. While
 *        BLE is off the service is committed when BLE comes up.
 * \return `true` if the service is registered.
 */
bool BleSerialModule::start() {
    if (state_ != core::ServiceState::INITIALIZED &&
        state_ != core::ServiceState::STOPPED) {
        return false;
    }

    if (!BleUartService::instance().init()) {
        LOG_E(TAG, "BLE Serial service registration failed");
        return false;
    }
    registerConsoleHooks();
    LOG_I(TAG, "BLE Serial service started");

    state_ = core::ServiceState::STARTED;
    return true;
}

/**
 * \brief Stops the module: removes the console hooks and the service.
 */
void BleSerialModule::stop() {
    unregisterConsoleHooks();
    BleUartService::instance().deinit();
    state_ = core::ServiceState::STOPPED;
}

/**
 * \brief Periodic module tick hook.
 * \param nowMs Current uptime in milliseconds.
 */
void BleSerialModule::onTick(uint32_t nowMs) {
    (void)nowMs;
    // Could check connection state changes here if needed
}

} // namespace cdc::mod_ble_serial

/**
 * \brief Registers BLE serial module initializer.
 */
extern "C" void mod_ble_serial_register() {
    cdc::core::ModuleRegistry::instance().registerInitializer([]() {
        auto& moduleReg = cdc::core::ModuleRegistry::instance();
        auto& module = cdc::mod_ble_serial::BleSerialModule::instance();

        moduleReg.registerModule(&module);

        if (!module.init()) {
            moduleReg.reportModuleError(module.getName(), "Init failed");
        }
    });
}
