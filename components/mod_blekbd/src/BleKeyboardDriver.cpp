/**
 * \file
 * \brief BLE keyboard client driver: HID over GATT host for keyboards.
 */

#include "mod_blekbd/BleKeyboardDriver.h"

#include "cdc_bleclient/BleClientManager.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/KeyboardInput.h"
#include "cdc_ui/LayoutSetting.h"
#include "cdc_log.h"
#include "esp_timer.h"

#include <cstdio>
#include <iterator>

namespace cdc::mod_blekbd {

namespace {

const char* TAG = "BleKbd";

using hal::BleUuid;
using hal::IBluetoothController;

// HID over GATT (HIDS 1.0, Bluetooth assigned numbers).
constexpr uint16_t UUID_HID_SERVICE = 0x1812;
constexpr uint16_t UUID_PROTOCOL_MODE = 0x2A4E;
constexpr uint16_t UUID_BOOT_KEYBOARD_INPUT = 0x2A22;
constexpr uint16_t UUID_REPORT_MAP = 0x2A4B;
constexpr uint16_t UUID_REPORT = 0x2A4D;
constexpr uint8_t PROTOCOL_MODE_BOOT = 0x00;

// GAP appearances (Bluetooth assigned numbers, 2.6): HID category 0x00F.
constexpr uint16_t APPEARANCE_KEYBOARD = 0x03C1;
constexpr uint16_t kAppearances[] = {APPEARANCE_KEYBOARD};
const bleclient::AdvMatch kMatch{UUID_HID_SERVICE, kAppearances,
                                 static_cast<uint8_t>(std::size(kAppearances))};

IBluetoothController* ble() {
    return hal::getBluetoothControllerInstance();
}

uint32_t monoMs() {
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

}  // namespace

BleKeyboardDriver& BleKeyboardDriver::instance() {
    static BleKeyboardDriver inst;
    return inst;
}

const char* BleKeyboardDriver::classLabel() const {
    return ui::tr("mod_blekbd.class");
}

const bleclient::AdvMatch& BleKeyboardDriver::advMatch() const {
    return kMatch;
}

void BleKeyboardDriver::onConnected(uint16_t connHandle) {
    conn_ = connHandle;
    protocolModeHandle_ = bootInputHandle_ = reportMapHandle_ = 0;
    reportCount_ = subscribeCount_ = subscribeIndex_ = 0;
    reportLayout_ = KeyboardReportLayout();
    decoder_.reset();
    protocol_.store(Protocol::NONE);
    phase_.store(Phase::DISCOVERING);
    auto* b = ble();
    if (!b || !b->discoverServiceByUuid(conn_, BleUuid::from16(UUID_HID_SERVICE))) fail();
}

void BleKeyboardDriver::onServiceDiscovered(const IBluetoothController::DiscoveredService* service) {
    if (phase_.load() != Phase::DISCOVERING) return;
    if (!service) {
        fail();
        return;
    }
    for (uint8_t i = 0; i < service->numCharacteristics; ++i) {
        const auto& c = service->characteristics[i];
        if (c.uuid == BleUuid::from16(UUID_PROTOCOL_MODE)) {
            protocolModeHandle_ = c.valueHandle;
        } else if (c.uuid == BleUuid::from16(UUID_BOOT_KEYBOARD_INPUT)) {
            bootInputHandle_ = c.valueHandle;
        } else if (c.uuid == BleUuid::from16(UUID_REPORT_MAP)) {
            reportMapHandle_ = c.valueHandle;
        } else if (c.uuid == BleUuid::from16(UUID_REPORT) && (c.properties & hal::GattProp::NOTIFY) &&
                   reportCount_ < MAX_REPORT_CHARS) {
            reportHandles_[reportCount_++] = c.valueHandle;
        }
    }

    auto* b = ble();
    if (!b) return;
    if (bootInputHandle_ && protocolModeHandle_) {
        const uint8_t mode = PROTOCOL_MODE_BOOT;
        if (!b->writeCharacteristic(conn_, protocolModeHandle_, &mode, sizeof(mode), false)) {
            fail();
            return;
        }
        reportLayout_ = bootReportLayout();
        protocol_.store(Protocol::BOOT);
        subscribe_[0] = bootInputHandle_;
        subscribeCount_ = 1;
        phase_.store(Phase::SUBSCRIBING);
        subscribeNext();
        return;
    }
    if (reportMapHandle_ && reportCount_ > 0) {
        phase_.store(Phase::READING_MAP);
        if (!b->readLongCharacteristic(conn_, reportMapHandle_)) fail();
        return;
    }
    LOG_W(TAG, "No keyboard reports in the HID service");
    unsupported();
}

void BleKeyboardDriver::onRead(uint16_t attrHandle, const uint8_t* data, uint16_t len) {
    if (phase_.load() != Phase::READING_MAP) return;
    if (attrHandle != reportMapHandle_ || !data) {
        fail();
        return;
    }
    reportLayout_ = parseKeyboardReportMap(data, len);
    if (!reportLayout_.found) {
        LOG_W(TAG, "Report Map without a supported keyboard report (%u bytes)", len);
        unsupported();
        return;
    }
    LOG_I(TAG, "Keyboard report id %u, %u bytes, keys at %u", reportLayout_.reportId,
          reportLayout_.length, reportLayout_.keysOffset);
    for (uint8_t i = 0; i < reportCount_; ++i) subscribe_[i] = reportHandles_[i];
    subscribeCount_ = reportCount_;
    protocol_.store(Protocol::REPORT);
    phase_.store(Phase::SUBSCRIBING);
    subscribeNext();
}

void BleKeyboardDriver::onWriteComplete(uint16_t attrHandle, int status) {
    if (phase_.load() != Phase::SUBSCRIBING) return;
    if (status != 0) LOG_W(TAG, "Subscription write to handle %u failed: %d", attrHandle, status);
    subscribeNext();
}

void BleKeyboardDriver::subscribeNext() {
    auto* b = ble();
    if (!b) return;
    if (subscribeIndex_ < subscribeCount_) {
        if (!b->subscribeToCharacteristic(conn_, subscribe_[subscribeIndex_++])) fail();
        return;
    }
    phase_.store(Phase::READY);
    ui::KeyboardInput::instance().setConnected(true);
    bleclient::BleClientManager::instance().linkReady(conn_);
    LOG_I(TAG, "Keyboard ready (%s protocol)", protocol_.load() == Protocol::BOOT ? "boot" : "report");
}

void BleKeyboardDriver::onNotification(uint16_t attrHandle, const uint8_t* data, uint16_t len) {
    if (phase_.load() != Phase::READY) return;
    if (protocol_.load() == Protocol::BOOT) {
        if (attrHandle != bootInputHandle_) return;
    } else {
        bool known = false;
        for (uint8_t i = 0; i < reportCount_; ++i) known = known || reportHandles_[i] == attrHandle;
        if (!known) return;
    }
    KeyboardReport report;
    if (!readKeyboardReport(reportLayout_, data, len, &report)) return;

    ui::KeyboardEvent events[KeyDecoder::MAX_EVENTS];
    const auto map = ui::LayoutSetting::external().map();
    const uint8_t n = decoder_.feed(map.get(), report, monoMs(), events);
    for (uint8_t i = 0; i < n; ++i) {
        if (!ui::KeyboardInput::instance().post(events[i])) {
            LOG_W(TAG, "Keyboard queue full, key dropped");
        }
    }
}

void BleKeyboardDriver::onDisconnected() {
    ui::KeyboardInput::instance().setConnected(false);
    conn_ = IBluetoothController::NO_CONNECTION;
    decoder_.reset();
    phase_.store(Phase::IDLE);
    protocol_.store(Protocol::NONE);
}

void BleKeyboardDriver::unsupported() {
    bleclient::BleClientManager::instance().linkUnusable(conn_);
    fail();
}

void BleKeyboardDriver::fail() {
    phase_.store(Phase::FAILED);
    ui::KeyboardInput::instance().setConnected(false);
    LOG_W(TAG, "Keyboard setup failed, dropping the link");
    if (auto* b = ble()) b->disconnectHandle(conn_);
}

void BleKeyboardDriver::describe(char* buf, size_t size) const {
    const char* state;
    switch (phase_.load()) {
        case Phase::READY:
            state = ui::tr(protocol_.load() == Protocol::BOOT ? "mod_blekbd.ready_boot"
                                                              : "mod_blekbd.ready_report");
            break;
        case Phase::FAILED:
            state = ui::tr("mod_blekbd.unsupported");
            break;
        default:
            state = ui::tr("mod_blekbd.setting_up");
            break;
    }
    snprintf(buf, size, "%s, %s", state, ui::LayoutSetting::external().label().c_str());
}

}  // namespace cdc::mod_blekbd
