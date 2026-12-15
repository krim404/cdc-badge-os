#pragma once

#include "cdc_bleclient/IBleClientDriver.h"
#include "mod_blekbd/HidReportParser.h"
#include "mod_blekbd/KeyTranslator.h"

#include <atomic>
#include <cstdint>

namespace cdc::mod_blekbd {

/**
 * \brief Client driver for BLE keyboards (HID over GATT host).
 *
 * On a secured link it discovers the HID service (0x1812). A keyboard with a
 * Boot Keyboard Input Report and a Protocol Mode characteristic is switched
 * to the boot protocol and read from that report. Otherwise the driver reads
 * the Report Map, finds the keyboard input report in it and subscribes to the
 * Report characteristics that notify; a notification of the keyboard
 * report's length is read as the keyboard report.
 * shortcut: report protocol identifies the keyboard report by its length; read
 * the Report Reference descriptors when a keyboard shares that length with
 * another input report.
 *
 * Keys go through the layout to KeyboardInput, which the main task
 * dispatches; the driver touches no view.
 */
class BleKeyboardDriver : public bleclient::IBleClientDriver {
public:
    /// Layout preference: follow the UI language (de: German, else US) or fixed.
    enum class LayoutChoice : uint8_t { AUTO = 0, US = 1, DE = 2 };

    static BleKeyboardDriver& instance();

    uint8_t classId() const override { return bleclient::DeviceClass::KEYBOARD; }
    const char* classLabel() const override;
    const bleclient::AdvMatch& advMatch() const override;
    void onConnected(uint16_t connHandle) override;
    void onServiceDiscovered(const hal::IBluetoothController::DiscoveredService* service) override;
    void onRead(uint16_t attrHandle, const uint8_t* data, uint16_t len) override;
    void onWriteComplete(uint16_t attrHandle, int status) override;
    void onNotification(uint16_t attrHandle, const uint8_t* data, uint16_t len) override;
    void onDisconnected() override;
    void describe(char* buf, size_t size) const override;

    /// \brief Sets the layout in use (main task; resolved from the choice and the language).
    void setLayout(KeyLayout layout) { layout_.store(layout); }
    KeyLayout layout() const { return layout_.load(); }

private:
    enum class Phase : uint8_t { IDLE, DISCOVERING, READING_MAP, SUBSCRIBING, READY, FAILED };
    enum class Protocol : uint8_t { NONE, BOOT, REPORT };

    static constexpr uint8_t MAX_REPORT_CHARS = 8;

    BleKeyboardDriver() = default;

    /// \brief Subscribes the next queued characteristic, or ends setup when none is left.
    void subscribeNext();
    /// \brief Ends the setup without a usable keyboard and drops the link.
    void fail();

    uint16_t conn_ = hal::IBluetoothController::NO_CONNECTION;
    std::atomic<Phase> phase_{Phase::IDLE};
    std::atomic<Protocol> protocol_{Protocol::NONE};
    std::atomic<KeyLayout> layout_{KeyLayout::US};

    uint16_t protocolModeHandle_ = 0;
    uint16_t bootInputHandle_ = 0;
    uint16_t reportMapHandle_ = 0;
    uint16_t reportHandles_[MAX_REPORT_CHARS] = {};
    uint8_t reportCount_ = 0;
    /// Characteristics to subscribe, in order; subscribeIndex_ is the next one.
    uint16_t subscribe_[MAX_REPORT_CHARS] = {};
    uint8_t subscribeCount_ = 0;
    uint8_t subscribeIndex_ = 0;

    KeyboardReportLayout reportLayout_;
    KeyDecoder decoder_;
};

}  // namespace cdc::mod_blekbd
