#pragma once

#include <cstddef>
#include <cstdint>

namespace cdc::bleclient {

/**
 * \brief A paired client device as the registry keeps it.
 */
struct ClientDevice {
    static constexpr size_t NAME_SIZE = 32;

    uint8_t addr[6] = {};       ///< Identity address, least significant byte first
    uint8_t addrType = 0;       ///< 0 = public, 1 = random
    uint8_t classId = 0;        ///< DeviceClass of its driver
    bool autoReconnect = true;  ///< The badge reconnects it while awake
    char name[NAME_SIZE] = {};  ///< Name when it was paired, UTF-8, untrusted
};

/**
 * \brief Paired BLE client devices, one persisted record per slot.
 *
 * The record format is fixed (encode(), decode()); a record that does not
 * decode is refused. Free of stack and storage types; not thread-safe, the
 * owner serializes access.
 */
class BleClientRegistry {
public:
    /// Devices kept; pairing another one needs a free slot.
    static constexpr uint8_t CAPACITY = 4;

    /// Format byte of a record.
    static constexpr uint8_t RECORD_FORMAT = 1;
    /// Bytes of one record: format, address, address type, class, flags, name.
    static constexpr size_t RECORD_SIZE = 1 + 6 + 1 + 1 + 1 + ClientDevice::NAME_SIZE;
    /// Bit of the flags byte: autoReconnect.
    static constexpr uint8_t FLAG_AUTO_RECONNECT = 1u << 0;

    /**
     * \brief Writes the persisted form of a device.
     * \return false for a device that cannot be stored (address type above 1,
     *         class NONE).
     */
    static bool encode(const ClientDevice& dev, uint8_t (&out)[RECORD_SIZE]);

    /**
     * \brief Reads a persisted record.
     * \return false for a record of another size or format, an address type
     *         above 1, class NONE, unknown flags or a name without terminator.
     */
    static bool decode(const uint8_t* in, size_t len, ClientDevice* out);

    /// \return Slot of an address, or -1.
    int find(const uint8_t addr[6], uint8_t addrType) const;

    /**
     * \brief Stores a device: in the slot of its address, else in a free slot.
     * \return The slot, or -1 when every slot holds another device.
     */
    int put(const ClientDevice& dev);

    /// \brief Loads a decoded record into a slot (at boot).
    bool load(int slot, const ClientDevice& dev);

    /// \brief Empties a slot. \return false for a slot out of range.
    bool erase(int slot);

    /// \brief Whether a slot holds a device.
    bool used(int slot) const;

    /// \brief Device of a used slot.
    const ClientDevice& at(int slot) const { return slots_[slot]; }
    ClientDevice& at(int slot) { return slots_[slot]; }

    /// \return Number of devices.
    uint8_t count() const;

    /// \brief Empties every slot.
    void clear();

private:
    static bool validSlot(int slot) { return slot >= 0 && slot < CAPACITY; }

    ClientDevice slots_[CAPACITY];
    bool used_[CAPACITY] = {};
};

}  // namespace cdc::bleclient
