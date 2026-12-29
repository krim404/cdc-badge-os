/**
 * \file
 * \brief Background beacon search: scan schedule, seen table, alert queue.
 */

#include "cdc_msg/BeaconSearch.h"
#include "cdc_msg/MessageTransfer.h"

#include "cdc_core/Raii.h"
#include "cdc_hal/IBluetoothController.h"
#include "cdc_hal/ISleepController.h"
#include "cdc_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

#include <cstring>
#include <sys/time.h>

namespace cdc::msg {

namespace {
constexpr const char* TAG      = "MSG_SEARCH";
constexpr const char* kNsMsg   = "msg";
constexpr const char* kKeySrch = "bsrch";
/// Poll period while awaitScan() waits for the scan to end.
constexpr uint32_t kAwaitPollMs = 50;
constexpr int64_t  kUsPerMs = 1000;
constexpr int64_t  kUsPerS = 1000000;

uint32_t monoMs()
{
    return static_cast<uint32_t>(esp_timer_get_time() / kUsPerMs);
}

uint32_t monoS()
{
    return static_cast<uint32_t>(esp_timer_get_time() / kUsPerS);
}

int64_t wallClockUs()
{
    struct timeval now = {};
    gettimeofday(&now, nullptr);
    return static_cast<int64_t>(now.tv_sec) * kUsPerS + now.tv_usec;
}
}  // namespace

void BeaconSearch::load()
{
    cdc::core::NvsScope nvs(kNsMsg, NVS_READONLY);
    uint8_t on = 0;  // default OFF
    if (nvs && nvs_get_u8(nvs, kKeySrch, &on) != ESP_OK) on = 0;
    enabled_ = (on != 0);
}

void BeaconSearch::persistEnabled()
{
    cdc::core::NvsScope nvs(kNsMsg, NVS_READWRITE);
    if (!nvs || nvs_set_u8(nvs, kKeySrch, enabled_ ? 1 : 0) != ESP_OK || nvs.commit() != ESP_OK) {
        LOG_W(TAG, "Search preference not stored");
    }
}

bool BeaconSearch::setEnabled(bool enabled)
{
    bool up = true;
    enabled_ = enabled;
    persistEnabled();

    auto* ble = cdc::hal::getBluetoothControllerInstance();
    if (enabled) {
        if (ble && !ble->isEnabled()) {
            LOG_I(TAG, "Auto-enabling BLE for the beacon search");
            up = ble->enable();
        }
    } else {
        if (scanning_ && ble) ble->stopBackgroundScan();
        scanning_ = false;
        seen_.clear();
        foundHead_ = foundCount_ = 0;
    }
    reconcile();
    return up;
}

void BeaconSearch::reconcile()
{
    auto* ble = cdc::hal::getBluetoothControllerInstance();
    const uint32_t wanted = enabled_ && ble && ble->isEnabled() ? kBeaconSearchPeriodS : 0;
    if (wanted == wakeupPeriodS_) return;
    auto* sleep = cdc::hal::getSleepControllerInstance();
    if (!sleep) return;
    sleep->setPeriodicWakeup(wanted);
    wakeupPeriodS_ = wanted;
}

bool BeaconSearch::startIfDue(bool radioBusy)
{
    if (!enabled_ || scanning_) return false;
    const int64_t slot = beaconSearchSlot(wallClockUs());
    if (haveSlot_ && slot == lastSlot_) return false;
    haveSlot_ = true;
    lastSlot_ = slot;

    auto* ble = cdc::hal::getBluetoothControllerInstance();
    if (radioBusy || !ble || !ble->isEnabled()) return false;
    if (!ble->startBackgroundScan(kBeaconSearchWindowMs)) {
        LOG_D(TAG, "Search slot skipped, scan refused");
        return false;
    }
    scanning_ = true;
    scanStartMs_ = monoMs();
    return true;
}

bool BeaconSearch::finishIfDone()
{
    if (!scanning_) return false;
    auto* ble = cdc::hal::getBluetoothControllerInstance();
    const bool complete = !ble || ble->isScanComplete();
    if (!complete && monoMs() - scanStartMs_ < kBeaconSearchWindowMs + kBeaconSearchGraceMs) {
        return false;
    }
    scanning_ = false;
    return complete && record();
}

bool BeaconSearch::awaitScan()
{
    auto* ble = cdc::hal::getBluetoothControllerInstance();
    while (scanning_ && ble && !ble->isScanComplete() &&
           monoMs() - scanStartMs_ < kBeaconSearchWindowMs + kBeaconSearchGraceMs) {
        vTaskDelay(pdMS_TO_TICKS(kAwaitPollMs));
    }
    return finishIfDone();
}

bool BeaconSearch::record()
{
    const uint8_t n = MessageTransfer::instance().getPeers(peers_, kBeaconSeenCapacity);
    const uint32_t nowS = monoS();
    auto* ble = cdc::hal::getBluetoothControllerInstance();
    bool anyNew = false;
    for (uint8_t i = 0; i < n; ++i) {
        if (seen_.observe(peers_[i].addr, peers_[i].name, nowS)) {
            // A known badge is shown by its stored name.
            char known[kNameBufSize];
            const bool isKnown = ble && ble->isKnownBadge(peers_[i].addr, peers_[i].addrType, known,
                                                          sizeof(known)) && known[0];
            queueFound(isKnown ? known : peers_[i].name);
            anyNew = true;
        }
    }
    LOG_D(TAG, "Search window: %u badges, new %d", static_cast<unsigned>(n), anyNew ? 1 : 0);
    return anyNew;
}

void BeaconSearch::queueFound(const char* name)
{
    if (foundCount_ >= kFoundQueueDepth) {
        LOG_D(TAG, "Alert queue full, badge counted only");
        return;
    }
    char* slot = found_[(foundHead_ + foundCount_) % kFoundQueueDepth];
    std::strncpy(slot, name, kNameBufSize - 1);
    slot[kNameBufSize - 1] = '\0';
    ++foundCount_;
}

bool BeaconSearch::takeFound(char* name, size_t size)
{
    if (foundCount_ == 0 || !name || size == 0) return false;
    std::strncpy(name, found_[foundHead_], size - 1);
    name[size - 1] = '\0';
    foundHead_ = static_cast<uint8_t>((foundHead_ + 1) % kFoundQueueDepth);
    --foundCount_;
    return true;
}

uint8_t BeaconSearch::recentCount()
{
    return seen_.countRecent(monoS());
}

}  // namespace cdc::msg
