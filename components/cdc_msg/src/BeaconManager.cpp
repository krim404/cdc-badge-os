/**
 * \file
 * \brief Beacon advertising + persisted preference for message transfer.
 */

#include "cdc_msg/BeaconManager.h"
#include "cdc_msg/MessageProfile.h"

#include "cdc_core/Raii.h"
#include "cdc_hal/IBluetoothController.h"
#include "cdc_log.h"
#include "esp_timer.h"
#include "nvs.h"

#include <cstring>

namespace cdc::msg {

namespace {
constexpr const char* TAG       = "MSG_BEACON";
constexpr const char* kNsMsg    = "msg";
constexpr const char* kKeyEna   = "ben";
constexpr const char* kKeyName  = "bname";
constexpr const char* kFallback = "Badge";  ///< Same on every badge.
/// Advertising that stays off this long is started again.
constexpr int64_t kRestartAfterUs = 1000000;

/// Read an NVS string via a roomy temp buffer, then truncate into \p out.
bool readNvsStr(const char* ns, const char* key, char* out, size_t outSize)
{
    cdc::core::NvsScope nvs(ns, NVS_READONLY);
    if (!nvs) return false;
    char tmp[64] = {};
    size_t len = sizeof(tmp);
    if (nvs_get_str(nvs, key, tmp, &len) != ESP_OK || tmp[0] == '\0') return false;
    std::strncpy(out, tmp, outSize - 1);
    out[outSize - 1] = '\0';
    return true;
}
}  // namespace

void BeaconManager::load()
{
    cdc::core::NvsScope nvs(kNsMsg, NVS_READONLY);
    uint8_t ena = 1;  // default ON
    if (nvs) {
        nvs_get_u8(nvs, kKeyEna, &ena);
    }
    enabled_ = (ena != 0);
    resolveName();
}

void BeaconManager::resolveName()
{
    std::memset(name_, 0, sizeof(name_));
    if (readNvsStr(kNsMsg, kKeyName, name_, sizeof(name_))) return;  // custom name
    std::strncpy(name_, kFallback, sizeof(name_) - 1);               // neutral default
}

void BeaconManager::persistEnabled()
{
    cdc::core::NvsScope nvs(kNsMsg, NVS_READWRITE);
    if (!nvs || nvs_set_u8(nvs, kKeyEna, enabled_ ? 1 : 0) != ESP_OK || nvs.commit() != ESP_OK) {
        LOG_W(TAG, "Beacon preference not stored");
    }
}

bool BeaconManager::setEnabled(bool enabled)
{
    enabled_ = enabled;
    persistEnabled();
    reconcile();

    auto* ble = cdc::hal::getBluetoothControllerInstance();
    if (!enabled || !ble || ble->isEnabled()) return true;
    LOG_I(TAG, "Auto-enabling BLE for beacon");
    if (ble->enable()) return true;
    LOG_E(TAG, "Beacon is on, but Bluetooth did not start");
    return false;
}

void BeaconManager::setName(const char* name)
{
    cdc::core::NvsScope nvs(kNsMsg, NVS_READWRITE);
    if (nvs) {
        if (name && name[0] != '\0') {
            nvs_set_str(nvs, kKeyName, name);
        } else {
            nvs_erase_key(nvs, kKeyName);  // empty restores the default
        }
        nvs.commit();
    }
    resolveName();

    auto* ble = cdc::hal::getBluetoothControllerInstance();
    if (ble && applied_) {
        ble->setDeviceName(name_);
        ble->startAdvertising();  // re-advertise to pick up the new name
    }
}

bool BeaconManager::isActive() const
{
    auto* ble = cdc::hal::getBluetoothControllerInstance();
    return enabled_ && applied_ && ble && ble->isEnabled() && ble->isAdvertising();
}

void BeaconManager::apply(cdc::hal::IBluetoothController& ble)
{
    ble.setDeviceName(name_);
    ble.addAdvertisingUuid(cdc::hal::BleUuid::from128(kMsgServiceUuid));
    ble.startAdvertising();
    applied_ = true;
    LOG_I(TAG, "Beacon advertised as '%s'", name_);
}

void BeaconManager::removeAdv(cdc::hal::IBluetoothController& ble)
{
    ble.removeAdvertisingUuid(cdc::hal::BleUuid::from128(kMsgServiceUuid));
    applied_ = false;
    LOG_I(TAG, "Beacon stopped");
}

void BeaconManager::bootApply()
{
    auto* ble = cdc::hal::getBluetoothControllerInstance();
    if (!enabled_ || !ble) return;
    reconcile();
    ble->enable();
}

void BeaconManager::reconcile()
{
    auto* ble = cdc::hal::getBluetoothControllerInstance();
    if (!ble) return;

    // The controller keeps the UUID while Bluetooth is off and keeps
    // advertising running across connections and scans.
    if (enabled_ != applied_) {
        if (enabled_) {
            apply(*ble);
        } else {
            removeAdv(*ble);
        }
        return;
    }

    // NimBLE reports no event when an incoming connection ends before it was
    // established. A pause the controller wants stays: startAdvertising()
    // starts nothing then.
    const int64_t nowUs = esp_timer_get_time();
    if (!applied_ || !ble->isEnabled() || ble->isAdvertising()) {
        offSinceUs_ = nowUs;
    } else if (nowUs - offSinceUs_ >= kRestartAfterUs) {
        offSinceUs_ = nowUs;
        ble->startAdvertising();
    }
}

}  // namespace cdc::msg
