#pragma once

#include "cdc_keyboard/KeyboardProviderBase.h"
#include <atomic>
#include <cstdint>
#include <cstddef>

namespace cdc::mod_blehid {

/**
 * BLE HID Keyboard Implementation
 *
 * BLE HID (HOGP) transport for the shared keyboard::KeyboardProviderBase.
 * The base owns the KeyboardEngine, the IKeyboardProvider typing surface and
 * the UnicodeMethod NVS persistence; this class implements only the BLE-specific
 * report delivery (IKeyReportSink::sendKeyReport via GATT notifications),
 * connection state and advertising, using the IBluetoothController API.
 */
class BleHidKeyboard : public keyboard::KeyboardProviderBase {
public:
    static BleHidKeyboard& instance();

    // Lifecycle
    bool init();
    void deinit();

    // IKeyboardProvider connection surface (transport-specific)
    bool isConnected() const override;
    const char* getStatusText() const override;
    bool setDiscoverable(bool on) override;
    bool keepReachable() override;
    uint8_t typingHosts(TypingHost* out, uint8_t max) const override;
    bool chooseTypingHost(const TypingHost& host) override;

    /// Drops the user's choice of the host to type into.
    void forgetTypingHost();

    // IKeyReportSink implementation (engine -> BLE delivery)
    bool sendKeyReport(uint8_t modifier, const uint8_t* keycodes,
                       uint8_t numKeys) override;

    // BLE HID control
    /// Advertises as a keyboard so a new host can pair, until a new host is
    /// bonded, closePairing() or stopAdvertising().
    bool startAdvertising();
    void stopAdvertising();
    /// \return true while the badge advertises as a keyboard.
    bool isAdvertising() const;

    /// Ends what startAdvertising() opened; bonded hosts still reconnect.
    void closePairing();

    // Connection callbacks (called from BluetoothController)
    void onConnect(uint16_t connHandle);
    void onDisconnect(uint16_t connHandle, int reason);
    void onEncryptionChange();
    void onHostSuspend();
    void onHostResume();

private:
    BleHidKeyboard() : keyboard::KeyboardProviderBase("mod_blehid") {}

    /// What the keyboard adds to the badge's advertising.
    enum class Advertising : uint8_t {
        NONE,       ///< Nothing.
        BONDED,     ///< The fast interval only: bonded hosts reconnect, new hosts see no keyboard.
        LINK_OPEN,  ///< Keyboard (HID UUID, appearance, fast interval) for keepReachable() without a bond.
        OPEN,       ///< Keyboard for startAdvertising() and setDiscoverable(true).
    };

    /// Bonded host that subscribed to the input report of the active protocol
    /// mode over a secure link: the chosen one, else the one that received the
    /// last text, else the first; NO_CONNECTION without one.
    uint16_t hostConnHandle() const;

    /// \return true if \p mode presents the badge as a keyboard.
    static bool presentsKeyboard(Advertising mode);

    /// \brief Puts \p mode into the advertising data; false if Bluetooth is off.
    bool setAdvertising(Advertising mode);

    bool initialized_ = false;
    std::atomic<Advertising> advertising_{Advertising::NONE};  ///< Main task and BLE host task
};

} // namespace cdc::mod_blehid
