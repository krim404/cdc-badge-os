#include "cdc_core/IKeyboardProvider.h"
#include "cdc_core/ServiceRegistry.h"

namespace cdc::core {

IKeyboardProvider* getKeyboard() {
    auto& registry = ServiceRegistry::instance();
    if (auto* wired = registry.request<IKeyboardProvider>(ServiceType::WIRED_KEYBOARD)) {
        return wired;
    }
    return registry.request<IKeyboardProvider>(ServiceType::KEYBOARD);
}

} // namespace cdc::core
