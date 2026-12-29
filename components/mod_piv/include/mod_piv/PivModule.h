#pragma once

#include "cdc_core/ModuleBase.h"

namespace cdc::mod_piv {

/**
 * \brief PIV smart-card module (NIST SP 800-73-4).
 *
 * Registers the PIV applet on the shared CCID interface. Keys lie in the
 * TROPIC01 secure element (P-256 and Ed25519 in 9A, 9C, 9E) or in the key
 * store, objects in the key store (src/piv_keys.cpp). Independent of any other
 * module; degrades gracefully when the CCID USB interface is unavailable. Shows
 * the touch confirmations the applet waits for on the main task (onTick) and
 * offers Settings > PIV touch, where the touch policy of a key can be made
 * stricter, and Settings > PIV PIN, the choice between the badge PIN and an own
 * PIN with PUK.
 */
class PivModule : public core::ModuleBase {
public:
    PivModule() : ModuleBase("mod_piv") {}

    const char* getVersion() const override { return "1.0"; }
    bool init() override;
    bool start() override;
    void stop() override;
    void quiesce() override;
    void onTick(uint32_t nowMs) override;
    void onLock() override;
    uint8_t getMenuItems(core::ModuleMenuItem* items, uint8_t maxItems) override;

    core::IModule::SlotRequest getSlotRequest() const override;
    void setSlotRange(const core::IModule::SlotRange& range) override;

    static PivModule& instance();

private:
    core::IModule::SlotRange slotRange_ = {};
    bool usbAcquired_ = false;
};

} // namespace cdc::mod_piv

extern "C" void mod_piv_register();
