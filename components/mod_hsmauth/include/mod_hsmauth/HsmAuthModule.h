#pragma once

#include "cdc_core/ModuleBase.h"

namespace cdc::mod_hsmauth {

/**
 * \brief YubiHSM Auth module.
 *
 * Registers the YubiHSM Auth applet on the shared CCID interface and shows the
 * confirmations the applet waits for on the main task (onTick). It has no menu:
 * a host manages the credentials.
 */
class HsmAuthModule : public core::ModuleBase {
public:
    HsmAuthModule() : ModuleBase("mod_hsmauth") {}

    const char* getVersion() const override { return "1.0"; }
    bool init() override;
    bool start() override;
    void stop() override;
    void quiesce() override;
    void onTick(uint32_t nowMs) override;

    static HsmAuthModule& instance();

private:
    bool usbAcquired_ = false;
};

}  // namespace cdc::mod_hsmauth

extern "C" void mod_hsmauth_register();
