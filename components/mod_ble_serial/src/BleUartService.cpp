/**
 * \file
 * \brief BLE Nordic UART Service implementation via platform Bluetooth abstraction.
 */

#include "mod_ble_serial/BleUartService.h"
#include "cdc_hal/IBluetoothController.h"
#include "cdc_log.h"
#include "cdc_core/StringUtils.h"
#include "serial_cmd/SerialCmd.h"
#include <cstring>

static const char* TAG = "BLE_UART";

namespace cdc::mod_ble_serial {

/** \brief NUS UUIDs in little-endian byte order for `BleUuid::from128`. */
static const uint8_t NUS_SVC_UUID[16] = {
    0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
    0x93, 0xf3, 0xa3, 0xb5, 0x01, 0x00, 0x40, 0x6e
};
/** \brief RX characteristic UUID (phone writes to badge). */
static const uint8_t NUS_RX_UUID[16] = {
    0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
    0x93, 0xf3, 0xa3, 0xb5, 0x02, 0x00, 0x40, 0x6e
};
/** \brief TX characteristic UUID (badge notifies phone). */
static const uint8_t NUS_TX_UUID[16] = {
    0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
    0x93, 0xf3, 0xa3, 0xb5, 0x03, 0x00, 0x40, 0x6e
};

/**
 * \brief Returns singleton BLE UART service instance.
 * \return Service singleton reference.
 */
BleUartService& BleUartService::instance() {
    static BleUartService* inst = new BleUartService();
    return *inst;
}

/**
 * \brief Initializes Nordic UART Service over BLE GATT.
 * \return `true` on successful initialization.
 */
bool BleUartService::init() {
    if (initialized_) {
        return true;
    }

    auto* ble = cdc::hal::getBluetoothControllerInstance();
    if (!ble) {
        LOG_E(TAG, "Bluetooth controller not available");
        return false;
    }

    // Define GATT characteristics via API types
    using namespace cdc::hal;

    static GattCharacteristic chars[2];

    // RX characteristic (phone writes to badge)
    chars[0].uuid = BleUuid::from128(NUS_RX_UUID);
    chars[0].properties = GattProp::WRITE | GattProp::WRITE_NO_RSP;
    chars[0].permissions = GattPerm::WRITE_ENC;
    chars[0].valueHandle = nullptr;
    chars[0].onWrite = [](uint16_t connHandle, uint16_t /*attrHandle*/,
                          const uint8_t* data, uint16_t len) -> int {
        BleUartService::instance().onRxData(connHandle, data, len);
        return 0;
    };
    chars[0].onRead = nullptr;

    // TX characteristic (badge notifies phone; READ_ENC limits notifications to a secure bonded link)
    chars[1].uuid = BleUuid::from128(NUS_TX_UUID);
    chars[1].properties = GattProp::NOTIFY;
    chars[1].permissions = GattPerm::READ_ENC;
    chars[1].valueHandle = &txCharHandle_;
    chars[1].onWrite = nullptr;
    chars[1].onRead = nullptr;

    // Register GATT service
    static GattServiceDef svcDef;
    svcDef.uuid = BleUuid::from128(NUS_SVC_UUID);
    svcDef.characteristics = chars;
    svcDef.numCharacteristics = 2;

    if (!ble->registerGattService(svcDef)) {
        LOG_E(TAG, "Failed to register NUS GATT service");
        return false;
    }

    // Advertise NUS service UUID so scanners can find us
    ble->addAdvertisingUuid(BleUuid::from128(NUS_SVC_UUID));
    ble->setFastAdvertising(cdc::hal::IBluetoothController::FAST_ADV_SERIAL, true);

    // Register connection callbacks
    connToken_ = ble->addConnectionCallback([](uint16_t connHandle) {
        BleUartService::instance().onConnectionChange(connHandle, true);
    });
    disconnToken_ = ble->addDisconnectionCallback([](uint16_t connHandle, int /*reason*/) {
        BleUartService::instance().onConnectionChange(connHandle, false);
    });

    applyRequestedDiscard();

    initialized_ = true;
    LOG_I(TAG, "NUS service registered (txHandle=%d)", txCharHandle_);
    return true;
}

/**
 * \brief Removes the NUS GATT service and resets the runtime state.
 */
void BleUartService::deinit() {
    if (!initialized_) {
        return;
    }

    auto* ble = cdc::hal::getBluetoothControllerInstance();
    if (ble) {
        ble->removeAdvertisingUuid(cdc::hal::BleUuid::from128(NUS_SVC_UUID));
        ble->setFastAdvertising(cdc::hal::IBluetoothController::FAST_ADV_SERIAL, false);
        ble->unregisterGattService(cdc::hal::BleUuid::from128(NUS_SVC_UUID));
        ble->removeConnectionCallback(connToken_);
        ble->removeDisconnectionCallback(disconnToken_);
        connToken_ = cdc::hal::IBluetoothController::INVALID_LISTENER;
        disconnToken_ = cdc::hal::IBluetoothController::INVALID_LISTENER;
    }

    releasePeer();
    initialized_ = false;
    LOG_I(TAG, "NUS service deinitialized");
}

/**
 * \brief Sends binary payload via TX notifications to the console peer.
 * \param data Data buffer.
 * \param len Data length.
 * \return Number of bytes sent.
 */
size_t BleUartService::send(const uint8_t* data, size_t len) {
    return sendTo(consolePeer_.load(std::memory_order_acquire), data, len);
}

/**
 * \brief Sends binary payload via TX notifications to one connection.
 * \param peer Connection handle.
 * \param data Data buffer.
 * \param len Data length.
 * \return Number of bytes sent.
 */
size_t BleUartService::sendTo(uint16_t peer, const uint8_t* data, size_t len) {
    if (!initialized_ || peer == cdc::hal::IBluetoothController::NO_CONNECTION ||
        !data || len == 0) {
        return 0;
    }

    // One sender at a time; also stops a log line from inside sendNotification.
    if (txInProgress_.exchange(true, std::memory_order_acquire)) {
        return 0;
    }

    auto* ble = cdc::hal::getBluetoothControllerInstance();
    if (!ble) {
        txInProgress_.store(false, std::memory_order_release);
        return 0;
    }

    uint16_t mtu = ble->getMtu(peer);
    // getMtu() returns the ATT payload size (MTU minus the 3-byte header);
    // a link with a payload below 4 bytes gets no output.
    if (mtu < 4) {
        txInProgress_.store(false, std::memory_order_release);
        return 0;
    }

    // A slow peer must not drain the shared buffer pool: the rest of the
    // output is dropped once the pool runs low.
    size_t sent = 0;
    while (sent < len && ble->bulkNotifyAllowed()) {
        size_t remaining = len - sent;
        uint16_t chunkLen = static_cast<uint16_t>(
            (remaining > mtu) ? mtu : remaining);

        if (!ble->sendNotification(peer, txCharHandle_, data + sent, chunkLen)) {
            break;
        }
        sent += chunkLen;
    }

    txInProgress_.store(false, std::memory_order_release);
    return sent;
}

/**
 * \brief Sends announcement lines to the secure, bonded TX subscriber while
 *        no console peer is bound, one line with its CR LF at a time.
 * \param lines UTF-8 lines as the console shows them, each ending in CR LF.
 */
void BleUartService::announce(const char* lines) {
    if (!initialized_ || !lines || isConnected()) return;
    auto* ble = cdc::hal::getBluetoothControllerInstance();
    if (!ble) return;
    const uint16_t subscriber = ble->getSecureSubscriber(txCharHandle_);
    if (subscriber == cdc::hal::IBluetoothController::NO_CONNECTION) return;
    cdc::core::forEachLine(lines, [this, subscriber](const char* line, size_t len) {
        const bool lineEnd = line[len] == '\n';
        sendTo(subscriber, reinterpret_cast<const uint8_t*>(line), lineEnd ? len + 1 : len);
        return true;
    });
}

/**
 * \brief Sends null-terminated string via BLE UART notifications.
 * \param str String to send.
 * \return Number of bytes sent.
 */
size_t BleUartService::send(const char* str) {
    if (!str) return 0;
    return send(reinterpret_cast<const uint8_t*>(str), strlen(str));
}

/**
 * \brief Returns whether TX path is currently ready.
 * \return `true` when initialized, a console peer is bound and the stack has
 *         room for bulk notifications.
 */
bool BleUartService::txReady() const {
    auto* ble = cdc::hal::getBluetoothControllerInstance();
    return initialized_ && isConnected() && ble && ble->bulkNotifyAllowed();
}

/**
 * \brief Returns number of buffered RX bytes.
 * \return Available byte count.
 */
size_t BleUartService::available() const {
    if (!initialized_ || discardRequested_.load(std::memory_order_acquire)) return 0;

    size_t head = rxHead_.load(std::memory_order_acquire);
    size_t tail = rxTail_.load(std::memory_order_acquire);

    if (head >= tail) {
        return head - tail;
    } else {
        return RX_BUFFER_SIZE - tail + head;
    }
}

/**
 * \brief Reads one byte from RX ring buffer.
 * \return Byte value or `-1` when empty.
 */
int BleUartService::getchar() {
    if (!initialized_) {
        return -1;
    }
    applyRequestedDiscard();
    if (available() == 0) {
        return -1;
    }

    size_t tail = rxTail_.load(std::memory_order_relaxed);
    uint8_t c = rxBuffer_[tail];
    rxTail_.store((tail + 1) % RX_BUFFER_SIZE, std::memory_order_release);
    return c;
}

/**
 * \brief Reads up to `maxLen` bytes from RX ring buffer.
 * \param buf Output buffer.
 * \param maxLen Maximum bytes to read.
 * \return Number of bytes read.
 */
size_t BleUartService::read(uint8_t* buf, size_t maxLen) {
    if (!buf || maxLen == 0) return 0;

    size_t count = 0;
    while (count < maxLen && available() > 0) {
        int c = getchar();
        if (c < 0) break;
        buf[count++] = static_cast<uint8_t>(c);
    }
    return count;
}

/**
 * \brief Returns whether a console peer is bound.
 * \return `true` while a console peer is bound.
 */
bool BleUartService::isConnected() const {
    return consolePeer_.load(std::memory_order_acquire) !=
           cdc::hal::IBluetoothController::NO_CONNECTION;
}

/**
 * \brief Appends RX data of the console peer to the RX ring buffer, binding
 *        the writer as console peer when none is bound and it is a secure TX
 *        subscriber. Bytes that do not fit are dropped.
 * \param connHandle Connection that wrote the data.
 * \param data Received payload.
 * \param len Payload length.
 */
void BleUartService::onRxData(uint16_t connHandle, const uint8_t* data, size_t len) {
    if (!data || len == 0) return;
    if (discardRequested_.load(std::memory_order_acquire)) return;

    uint16_t peer = consolePeer_.load(std::memory_order_acquire);
    if (peer == cdc::hal::IBluetoothController::NO_CONNECTION) {
        auto* ble = cdc::hal::getBluetoothControllerInstance();
        if (!ble || !ble->isSecureSubscriber(connHandle, txCharHandle_)) {
            LOG_W(TAG, "RX of handle %d dropped: not subscribed to TX over a secure link",
                  connHandle);
            return;
        }
        peer = connHandle;
        consolePeer_.store(peer, std::memory_order_release);
        LOG_I(TAG, "Console bound to handle %d", peer);
    }
    if (connHandle != peer) {
        LOG_W(TAG, "RX of handle %d dropped: console bound to handle %d", connHandle, peer);
        return;
    }

    size_t head = rxHead_.load(std::memory_order_relaxed);
    const size_t tail = rxTail_.load(std::memory_order_acquire);
    size_t stored = 0;
    while (stored < len) {
        const size_t nextHead = (head + 1) % RX_BUFFER_SIZE;
        if (nextHead == tail) break;
        rxBuffer_[head] = data[stored++];
        head = nextHead;
    }
    rxHead_.store(head, std::memory_order_release);
    if (stored < len) {
        LOG_W(TAG, "RX buffer full, %u bytes dropped", static_cast<unsigned>(len - stored));
    }
}

/**
 * \brief Handles BLE connection state changes. A connection event for the
 *        console peer's handle releases the console peer.
 * \param connHandle Connection whose state changed.
 * \param connected New connection state.
 */
void BleUartService::onConnectionChange(uint16_t connHandle, bool connected) {
    LOG_I(TAG, "Device %s (handle=%d)", connected ? "connected" : "disconnected", connHandle);
    if (connHandle == consolePeer_.load(std::memory_order_acquire)) {
        releasePeer();
    }
    if (connected) {
        if (onConnect_) onConnect_();
    } else {
        if (onDisconnect_) onDisconnect_();
    }
}

/**
 * \brief Releases the console peer: blocks RX until the reader has discarded
 *        the pending bytes and ends the BLE console's shell session.
 */
void BleUartService::releasePeer() {
    // Requested before the discard: once the reader sees the discard, the
    // shell sees the session end.
    serial::SerialCmd::requestSessionEnd(CONSOLE_ROUTE_HOOK);
    discardRequested_.store(true, std::memory_order_release);
    consolePeer_.store(cdc::hal::IBluetoothController::NO_CONNECTION,
                       std::memory_order_release);
}

/**
 * \brief Applies a requested discard on the reader side: no console peer,
 *        RX buffer zeroed and empty, RX accepted again.
 */
void BleUartService::applyRequestedDiscard() {
    if (!discardRequested_.load(std::memory_order_acquire)) return;
    consolePeer_.store(cdc::hal::IBluetoothController::NO_CONNECTION,
                       std::memory_order_release);
    memset(rxBuffer_, 0, sizeof(rxBuffer_));
    rxTail_.store(rxHead_.load(std::memory_order_acquire), std::memory_order_release);
    discardRequested_.store(false, std::memory_order_release);
}

} // namespace cdc::mod_ble_serial
