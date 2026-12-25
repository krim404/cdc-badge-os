#pragma once

#include "cdc_bleclient/BleClientRegistry.h"
#include "cdc_bleclient/IBleClientDriver.h"
#include "cdc_hal/IBluetoothController.h"

#include <cstddef>
#include <cstdint>
#include <mutex>

namespace cdc::bleclient {

/**
 * \brief BLE client devices: the badge as central and GATT client of paired
 *        devices such as keyboards.
 *
 * Owns the device registry (persisted in NVS), the drivers registered by
 * modules and the one client link the badge keeps at a time: it pairs a new
 * device, reconnects the paired ones while the badge is awake and hands each
 * secured link to the driver of its class. A client device's bond is a host
 * bond of the controller: it counts against MAX_BONDED_DEVICES and shows
 * under Paired devices.
 *
 * Threading: init(), tick() and every query and action run on the main task.
 * The BLE listeners run on the NimBLE host task and call drivers there. The
 * manager's mutex is a leaf lock: no controller call and no driver call is
 * made while it is held.
 */
class BleClientManager {
public:
    /// Drivers registered at the same time.
    static constexpr uint8_t MAX_DRIVERS = 4;
    /// Time a pairing connect waits for the device to advertise.
    static constexpr uint32_t PAIR_CONNECT_TIMEOUT_MS = hal::IBluetoothController::DEFAULT_CONNECT_TIMEOUT_MS;
    /// Time a reconnect attempt waits for the device to advertise.
    static constexpr uint32_t RECONNECT_WINDOW_MS = 2500;
    /// Pause between reconnect attempts; advertising runs meanwhile.
    static constexpr uint32_t RECONNECT_GAP_MS = 3500;
    /// Time a link may take to become secure, the user's pairing answer included.
    static constexpr uint32_t SECURE_TIMEOUT_MS = 60000;

    /// Progress of the pairing started with pair().
    enum class PairState : uint8_t {
        IDLE,        ///< No pairing runs
        CONNECTING,  ///< Waiting for the device to accept the connection
        SECURING,    ///< Pairing: the code prompt waits for the user
        DONE,        ///< Paired, set up by its driver and stored
        FAILED,      ///< Connection or pairing failed or was cancelled
    };

    /// A paired device for the device list.
    struct DeviceInfo {
        int slot = -1;           ///< Registry slot, the handle of the actions below
        ClientDevice device;
        bool bonded = false;     ///< The controller keeps its bond (BLE on only)
        bool connected = false;  ///< Its link is up and secured
    };

    static BleClientManager& instance();

    /// \brief Loads the registry and adds the BLE listeners. Main task, once at boot.
    void init();

    /// \brief Adds a driver (module start). \return false when the table is full.
    bool registerDriver(IBleClientDriver* driver);

    /// \brief Removes a driver (module stop) and ends its link.
    void unregisterDriver(IBleClientDriver* driver);

    /// \return The driver that handles a scanned device, or nullptr.
    const IBleClientDriver* driverFor(const hal::BleScanResult& device) const;

    /// \return The driver of a device class, or nullptr.
    const IBleClientDriver* driverOfClass(uint8_t classId) const;

    /**
     * \brief Starts pairing a scanned device: connect, pair with the code
     *        prompt, store it and hand it to its driver. A reconnect attempt
     *        that runs gives way.
     * \return false if no driver handles it, BLE is off, a client link is up,
     *         the registry is full or the connect could not start.
     */
    bool pair(const hal::BleScanResult& device);

    /// \return Progress of the last pair().
    PairState pairState() const;

    /// \brief Cancels a running pairing; a finished one returns to IDLE.
    void endPairing();

    /// \return Whether a client link is up or being set up (one at a time).
    bool linkBusy() const;

    /// \return Whether the registry has no free slot.
    bool registryFull() const;

    /**
     * \brief Lists the paired devices.
     * \return Number written to \p out.
     */
    uint8_t devices(DeviceInfo* out, uint8_t maxCount) const;

    /**
     * \brief Connect (on) or disconnect (off) a device: sets its persisted
     *        auto-reconnect and starts or ends its link.
     */
    void setConnected(int slot, bool on);

    /// \brief Disconnects a device, deletes its bond and removes it from the registry.
    void forget(int slot);

    /**
     * \brief Status line of a device from its driver while it is connected.
     * \return false if it is not connected.
     */
    bool describe(int slot, char* buf, size_t size) const;

    /// \brief Pairing progress, link timeouts and reconnects. Main task, awake only.
    void tick(uint32_t nowMs);

    /**
     * \brief A driver finished setting up its link. Any task. A new pairing
     *        is stored only now.
     */
    void linkReady(uint16_t conn);

    /**
     * \brief A driver found its device unusable (for example no keyboard
     *        report). Any task. A new pairing is not stored and its bond is
     *        deleted; a paired device is no longer reconnected. The driver
     *        drops the link itself.
     */
    void linkUnusable(uint16_t conn);

private:
    enum class LinkState : uint8_t { IDLE, CONNECTING, SECURING, ACTIVE };

    struct Link {
        LinkState state = LinkState::IDLE;
        uint16_t conn = hal::IBluetoothController::NO_CONNECTION;
        uint8_t addr[6] = {};
        uint8_t addrType = 0;
        IBleClientDriver* driver = nullptr;
        int slot = -1;             ///< Registry slot, -1 while a new device pairs
        bool pairing = false;      ///< Set up by pair()
        uint32_t deadlineMs = 0;   ///< End of CONNECTING or SECURING
        char name[ClientDevice::NAME_SIZE] = {};
    };

    BleClientManager() = default;

    void onConnect(uint16_t conn);
    void onDisconnect(uint16_t conn);
    void onEncChange(uint16_t conn, int status);
    void onDiscovery(uint16_t conn, const hal::IBluetoothController::DiscoveredService* svc, bool complete);
    void onRead(uint16_t conn, uint16_t attr, const uint8_t* data, uint16_t len);
    void onWrite(uint16_t conn, uint16_t attr, int status);
    void onNotify(uint16_t conn, uint16_t attr, const uint8_t* data, uint16_t len);

    /// \brief Driver of the active link \p conn, or nullptr.
    IBleClientDriver* activeDriver(uint16_t conn) const;
    IBleClientDriver* findDriver(uint8_t classId) const;
    /// \brief Ends the link state; the caller holds mutex_. \return the driver to tell, or nullptr.
    IBleClientDriver* resetLink(uint32_t nowMs);
    /// \brief Starts a reconnect attempt to the next due device.
    void startReconnect(uint32_t nowMs);
    /// \brief Whether an address is a paired device or the one that pairs. Any task.
    bool isClientDevice(const uint8_t addr[6], uint8_t addrType) const;
    /// \brief Whether the controller keeps a bond for an address.
    static bool isBonded(const uint8_t addr[6], uint8_t addrType);

    void loadRegistry();
    /// \brief Writes a slot of the registry to NVS, or erases its record when free.
    void persist(int slot, const ClientDevice* dev, bool used) const;

    mutable std::mutex mutex_;
    IBleClientDriver* drivers_[MAX_DRIVERS] = {};
    BleClientRegistry registry_;
    Link link_;
    PairState pairState_ = PairState::IDLE;
    /// A new pairing is secured; its driver has not reported ready yet.
    bool awaitingReady_ = false;
    /// A new pairing is ready: tick() stores pendingDevice_.
    bool commitPending_ = false;
    ClientDevice pendingDevice_;
    /// A new pairing proved unusable: tick() deletes the bond of this device.
    bool forgetPending_ = false;
    ClientDevice forgetDevice_;
    /// Registry slot of a paired device that proved unusable, or -1.
    int unusableSlot_ = -1;
    /// End of the last link or attempt; the next reconnect waits RECONNECT_GAP_MS.
    uint32_t lastEndMs_ = 0;
    /// Registry slot the next reconnect attempt starts its search at.
    int nextSlot_ = 0;
    bool initialized_ = false;
};

}  // namespace cdc::bleclient
