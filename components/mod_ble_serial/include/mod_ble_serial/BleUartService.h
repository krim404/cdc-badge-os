#pragma once

#include "cdc_hal/IBluetoothController.h"
#include <atomic>
#include <cstdint>
#include <cstddef>
#include <functional>

namespace cdc::mod_ble_serial {

/**
 * BLE UART Service (Nordic UART Service compatible)
 *
 * Provides serial communication over BLE using IBluetoothController API only.
 * - Service UUID: 6E400001-B5A3-F393-E0A9-E50E24DCCA9E
 * - RX UUID: 6E400002-... (Write, Write Without Response)
 * - TX UUID: 6E400003-... (Notify)
 *
 * The console is bound to one connection, the console peer: the first
 * connection that writes to RX while it is subscribed to TX over an encrypted,
 * MITM-authenticated link to a bonded peer. RX bytes of every other connection
 * are dropped and TX goes to the console peer only, apart from announce().
 * When the console peer
 * disconnects (or the service is deinitialized) the binding is released, the
 * pending RX bytes are discarded and the BLE console's shell session ends.
 */
class BleUartService {
public:
    /**
     * Initialize the GATT service via IBluetoothController API
     * @return true if successful
     */
    bool init();

    /**
     * Deinitialize the GATT service
     */
    void deinit();

    /**
     * Check if service is initialized
     */
    bool isInitialized() const { return initialized_; }

    // === TX (Badge -> Phone) ===

    /**
     * Send data to the console peer; nothing is sent while none is bound or
     * another send runs, and the rest is dropped once the stack's buffer pool
     * runs low (IBluetoothController::bulkNotifyAllowed)
     * @param data Data to send
     * @param len Data length
     * @return Number of bytes sent
     */
    size_t send(const uint8_t* data, size_t len);

    /**
     * Send speech output announcement lines to the connection that is
     * subscribed to TX over an encrypted, MITM-authenticated link to a bonded
     * peer, while no console peer is bound; the console peer gets them through
     * the console. Each line goes out as it is, with its CR LF, in one send.
     * @param lines UTF-8 lines as the console shows them, each ending in CR LF
     */
    void announce(const char* lines);

    /**
     * Send string to the console peer, see send(const uint8_t*, size_t)
     * @param str Null-terminated string
     * @return Number of bytes sent
     */
    size_t send(const char* str);

    /**
     * Check if TX is ready: a console peer is bound and the stack has room
     * for bulk notifications (IBluetoothController::bulkNotifyAllowed)
     */
    bool txReady() const;

    // === RX (Phone -> Badge) ===

    /**
     * Check if data is available to read
     * @return Number of bytes available, 0 while a discard is pending
     */
    size_t available() const;

    /**
     * Read single character. Applies a pending discard first. Called only
     * from the reading (application) task.
     * @return Character or -1 if none available
     */
    int getchar();

    /**
     * Read data into buffer
     * @param buf Output buffer
     * @param maxLen Maximum bytes to read
     * @return Number of bytes read
     */
    size_t read(uint8_t* buf, size_t maxLen);

    // === Connection State ===

    /**
     * Check if a console peer is bound
     */
    bool isConnected() const;

    // === Callbacks (invoked by API) ===

    /**
     * Handle incoming RX data (called from the GATT write callback in the BLE
     * host task). Binds the writer as console peer when none is bound and it
     * qualifies; drops the data of any other connection and the bytes that do
     * not fit into the RX buffer.
     * @param connHandle Connection that wrote the data
     */
    void onRxData(uint16_t connHandle, const uint8_t* data, size_t len);

    /**
     * Handle connection state change (called from BLE connection callbacks).
     * A disconnect of the console peer releases it. A new connection with the
     * console peer's handle releases a binding whose disconnect was never
     * reported.
     * @param connHandle Connection whose state changed
     */
    void onConnectionChange(uint16_t connHandle, bool connected);

    // === Application Callbacks ===

    using ConnectCallback = std::function<void()>;
    using DisconnectCallback = std::function<void()>;

    void setOnConnect(ConnectCallback cb) { onConnect_ = cb; }
    void setOnDisconnect(DisconnectCallback cb) { onDisconnect_ = cb; }

    // === Singleton ===
    static BleUartService& instance();

private:
    BleUartService() = default;

    bool initialized_ = false;

    // GATT handle for TX characteristic (populated by registerGattService)
    uint16_t txCharHandle_ = 0;

    // Callbacks
    ConnectCallback onConnect_;
    DisconnectCallback onDisconnect_;

    /** Send data to one connection, see send(). */
    size_t sendTo(uint16_t peer, const uint8_t* data, size_t len);

    /** Release the console peer, request the RX discard, end the BLE shell session. */
    void releasePeer();

    /** Reader side of a requested discard: zero the RX buffer and empty it. */
    void applyRequestedDiscard();

    // Console peer connection, NO_CONNECTION while none is bound.
    std::atomic<uint16_t> consolePeer_{cdc::hal::IBluetoothController::NO_CONNECTION};

    // RX ring buffer. Only the BLE host task (writer) moves rxHead_, only the
    // application task (reader) moves rxTail_. While discardRequested_ is set
    // the writer accepts no bytes and binds no peer; the reader clears it
    // after it emptied the ring.
    static constexpr size_t RX_BUFFER_SIZE = 1024;
    uint8_t rxBuffer_[RX_BUFFER_SIZE] = {};
    std::atomic<size_t> rxHead_{0};
    std::atomic<size_t> rxTail_{0};
    std::atomic<bool> discardRequested_{false};

    // TX state: set while one task sends; a second sender (another task or a
    // log line from inside sendNotification) drops its output.
    std::atomic<bool> txInProgress_{false};

    // BLE callback tokens for safe removal on deinit.
    cdc::hal::IBluetoothController::ListenerToken connToken_ =
        cdc::hal::IBluetoothController::INVALID_LISTENER;
    cdc::hal::IBluetoothController::ListenerToken disconnToken_ =
        cdc::hal::IBluetoothController::INVALID_LISTENER;
};

} // namespace cdc::mod_ble_serial
