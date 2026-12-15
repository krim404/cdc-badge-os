#pragma once

#include "cdc_core/IModule.h"

namespace cdc::mod_blekbd {

/**
 * \brief BLE keyboard module: registers the keyboard driver with the BLE
 *        client layer while started and offers the keyboard layout choice
 *        under Settings > Bluetooth.
 */
class BleKeyboardModule : public core::IModule {
public:
    const char* getName() const override { return "mod_blekbd"; }
    core::ServiceState getState() const override { return state_; }
    bool init() override;
    bool start() override;
    void stop() override;
    void onTick(uint32_t nowMs) override;

    const char* getVersion() const override { return "1.0"; }
    uint8_t getMenuItems(core::ModuleMenuItem* items, uint8_t maxItems) override;

    static BleKeyboardModule& instance();

private:
    BleKeyboardModule() = default;
    core::ServiceState state_ = core::ServiceState::UNINITIALIZED;
};

} // namespace cdc::mod_blekbd

extern "C" void mod_blekbd_register();
