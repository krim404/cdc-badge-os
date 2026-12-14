#pragma once

#include "cdc_core/IModule.h"

namespace cdc::mod_ble_serial {

/**
 * BLE Serial Module
 *
 * Provides serial command interface over Bluetooth Low Energy
 * using Nordic UART Service (NUS).
 *
 * The module state is the BLE serial switch of Settings > Bluetooth: while
 * the module runs, serial commands work over BLE just like over USB.
 */
class BleSerialModule : public core::IModule {
public:
    // === IService ===
    const char* getName() const override { return "mod_ble_serial"; }
    core::ServiceState getState() const override { return state_; }
    bool init() override;
    bool start() override;
    void stop() override;

    // === IModule ===
    const char* getVersion() const override { return "1.0"; }
    void onTick(uint32_t nowMs) override;

    /**
     * Singleton access
     */
    static BleSerialModule& instance();

private:
    BleSerialModule() = default;

    core::ServiceState state_ = core::ServiceState::UNINITIALIZED;

    // Console hooks
    void registerConsoleHooks();
    void unregisterConsoleHooks();
};

} // namespace cdc::mod_ble_serial

// C registration function
extern "C" void mod_ble_serial_register();
