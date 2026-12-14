// Host-test shim for cdc_core/ModuleRegistry.h: only the lock state that
// MessageTransfer reads.
#pragma once

namespace cdc::core {

class ModuleRegistry {
public:
    static ModuleRegistry& instance() {
        static ModuleRegistry reg;
        return reg;
    }
    bool isLocked() const { return locked; }

    bool locked = false;
};

}  // namespace cdc::core
