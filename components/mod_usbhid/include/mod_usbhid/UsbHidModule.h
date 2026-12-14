#pragma once

#include "cdc_core/IModule.h"

namespace cdc::mod_usbhid {

/**
 * USB HID Keyboard Module
 *
 * Default-disabled module that types over the USB cable. On start() it acquires
 * the UsbManager Keyboard interface slot and provides the
 * core::ServiceType::WIRED_KEYBOARD service, which core::getKeyboard() prefers
 * over the BLE keyboard for auto-type (TOTP/password) for as long as it runs;
 * stop() withdraws it. Competes for the single Keyboard HID slot with mod_otphid;
 * when the USB endpoint budget is full (CDC + FIDO2 + CCID), it suspends the
 * CCID interface while it runs.
 */
class UsbHidModule : public core::IModule {
public:
    const char* getName() const override { return "mod_usbhid"; }
    core::ServiceState getState() const override { return state_; }
    bool init() override;
    bool start() override;
    void stop() override;

    const char* getVersion() const override { return "1.0"; }
    uint8_t getMenuItems(core::ModuleMenuItem* items, uint8_t maxItems) override;

    static UsbHidModule& instance();

private:
    UsbHidModule() = default;
    core::ServiceState state_ = core::ServiceState::UNINITIALIZED;
};

} // namespace cdc::mod_usbhid

extern "C" void mod_usbhid_register();
