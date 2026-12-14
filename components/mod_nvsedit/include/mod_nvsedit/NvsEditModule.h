#pragma once

#include "cdc_core/ModuleBase.h"

namespace cdc::mod_nvsedit {

/**
 * NVS Editor Module
 *
 * Expert menu entry for browsing NVS (Non-Volatile Storage): namespaces, keys
 * with their types, integer values, and the length of strings and blobs.
 * Delete actions require FEATURE_NVS_EDIT=1 at build time and are never
 * offered for the wipe markers (core::kBootProfileNs).
 */
class NvsEditModule : public cdc::core::ModuleBase {
public:
    NvsEditModule() : ModuleBase("mod_nvsedit") {}

    // IService - init is module-specific; start/stop inherited from ModuleBase
    bool init() override;

    // IModule
    const char* getVersion() const override { return "1.0.0"; }
    uint8_t getMenuItems(cdc::core::ModuleMenuItem* items, uint8_t maxItems) override;
};

} // namespace cdc::mod_nvsedit

// Registration function (called by auto-generated code)
extern "C" void mod_nvsedit_register();
