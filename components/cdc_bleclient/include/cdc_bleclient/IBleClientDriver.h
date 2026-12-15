#pragma once

#include "cdc_hal/IBluetoothController.h"

#include <cstddef>
#include <cstdint>

namespace cdc::bleclient {

/**
 * \brief Device class identifiers. Each driver handles one class; the value
 *        is persisted in the device registry and never reused.
 */
namespace DeviceClass {
constexpr uint8_t NONE = 0;
constexpr uint8_t KEYBOARD = 1;
}  // namespace DeviceClass

/**
 * \brief What a driver recognizes in the advertising data of a device it
 *        can handle: one of its appearances, or its service without any
 *        appearance.
 */
struct AdvMatch {
    uint16_t serviceUuid16 = 0;             ///< 16-bit service UUID, 0 for none
    const uint16_t* appearances = nullptr;  ///< GAP appearances that match by themselves
    uint8_t appearanceCount = 0;
};

/**
 * \brief Whether advertising data matches: it carries one of the appearances,
 *        or the service UUID and no appearance at all.
 * \param match What the driver recognizes.
 * \param advData AD structures of an advertising PDU.
 * \param len Length of \p advData.
 */
bool matchesAdvertisement(const AdvMatch& match, const uint8_t* advData, uint8_t len);

/**
 * \brief Driver of one class of BLE client devices: devices the badge connects
 *        to as central and uses as GATT client.
 *
 * BleClientManager owns the link: it connects, secures and reconnects it and
 * hands the driver a link that is encrypted with an authenticated bond. The
 * driver does the GATT work on it: discovery, subscriptions, and the data the
 * device notifies. Every on*() callback runs on the NimBLE host task, only for
 * the driver's own link, without a manager lock held; it must not touch views.
 * describe() runs on the main task.
 */
class IBleClientDriver {
public:
    virtual ~IBleClientDriver() = default;

    /// \brief Device class, one of DeviceClass.
    virtual uint8_t classId() const = 0;

    /// \brief Translated short name of the class (tr(), CP437), for lists (e.g. "Keyboard").
    virtual const char* classLabel() const = 0;

    /// \brief Devices the driver can handle, by their advertising data.
    virtual const AdvMatch& advMatch() const = 0;

    /**
     * \brief The link is up and secured. Start the GATT work here.
     * \param connHandle Connection handle of the link.
     */
    virtual void onConnected(uint16_t connHandle) = 0;

    /// \brief A service discovery the driver started ended (\p service nullptr on failure).
    virtual void onServiceDiscovered(const hal::IBluetoothController::DiscoveredService* service) {
        (void)service;
    }

    /// \brief A read the driver started ended (\p attrHandle 0 on failure).
    virtual void onRead(uint16_t attrHandle, const uint8_t* data, uint16_t len) {
        (void)attrHandle; (void)data; (void)len;
    }

    /// \brief A write with response the driver started ended.
    virtual void onWriteComplete(uint16_t attrHandle, int status) {
        (void)attrHandle; (void)status;
    }

    /// \brief The device sent a notification or indication.
    virtual void onNotification(uint16_t attrHandle, const uint8_t* data, uint16_t len) = 0;

    /// \brief The link ended. The driver drops every state of it.
    virtual void onDisconnected() = 0;

    /**
     * \brief One status line of the connected device for the device list.
     * \param buf Output, CP437 display text like tr() returns.
     * \param size Size of \p buf.
     */
    virtual void describe(char* buf, size_t size) const = 0;
};

}  // namespace cdc::bleclient
