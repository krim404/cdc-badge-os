/**
 * \file A11ySetting.cpp
 * \brief The speech output setting and the Bluetooth links it needs.
 */

#include "cdc_ui/A11ySetting.h"
#include "cdc_core/IKeyboardProvider.h"
#include "cdc_core/NvsU8Setting.h"
#include "cdc_core/ServiceRegistry.h"

#include <atomic>
#include <cstring>

namespace cdc::ui::a11y {

static core::NvsU8Setting s_setting{NVS_NAMESPACE, "a11y_out"};
static std::atomic<BleAnnouncer> s_bleAnnouncer{nullptr};
static std::atomic<bool> s_bluetoothPaused{false};

void loadSetting() { s_setting.load(0); }

uint8_t setting() { return s_setting.value() & (OUT_ON | OUT_TRANSPORTS); }

bool storeSetting(uint8_t value) { return s_setting.storeIfChanged(value); }

bool wiredKeyboard() {
    return core::ServiceRegistry::instance().request<core::IKeyboardProvider>(
               core::ServiceType::WIRED_KEYBOARD) != nullptr;
}

void pauseBluetooth() { s_bluetoothPaused.store(true); }

bool bluetoothPaused() { return s_bluetoothPaused.load(); }

uint8_t bluetoothLinks() {
    if (bluetoothPaused()) return 0;
    return linkNeeds(outputOn(), setting() & OUT_TRANSPORTS, wiredKeyboard());
}

bool needsModule(const char* moduleName) {
    if (!moduleName) return false;
    const uint8_t links = bluetoothLinks();
    return ((links & LINK_NUS) && strcmp(moduleName, NUS_MODULE) == 0) ||
           ((links & LINK_HID) && strcmp(moduleName, HID_MODULE) == 0);
}

void setBleAnnouncer(BleAnnouncer announcer) { s_bleAnnouncer.store(announcer); }

BleAnnouncer bleAnnouncer() { return s_bleAnnouncer.load(); }

}  // namespace cdc::ui::a11y
