#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace cdc::hal {

/**
 * Decides which pairing may store a bond. The bond store callbacks of the
 * stack name only an identity address the peer chose, so the gate keeps, per
 * connection, whether the user accepted its pairing and which connection
 * completes a pairing right now.
 *
 * A security record is admitted only while a pairing the user accepted
 * completes (\ref begin to \ref end) and the caller finds the record
 * acceptable. After a refusal the link stays refused until it drops: the
 * stack already took over the claimed identity address for it, so neither
 * that address nor its bonded state may be trusted.
 *
 * Free of BLE stack types; not thread-safe, the owner serializes access.
 *
 * \tparam Links Connection slots
 */
template <size_t Links>
class BondGate {
public:
    /** Forget every connection. */
    void clear() {
        for (auto& l : links_) l = Link{};
        completing_ = -1;
    }

    /**
     * A connection came up in a slot.
     * \param peripheral true for a peer that connected to this device
     */
    void open(size_t slot, uint16_t conn, bool peripheral) {
        if (slot >= Links) return;
        close(slot);
        links_[slot].used = true;
        links_[slot].conn = conn;
        links_[slot].peripheral = peripheral;
    }

    /** The connection of a slot is gone. */
    void close(size_t slot) {
        if (slot >= Links) return;
        links_[slot] = Link{};
        if (completing_ == static_cast<int>(slot)) completing_ = -1;
    }

    /** The user accepted (or not yet) the pairing that runs on a connection. */
    void setAccepted(uint16_t conn, bool accepted) {
        const int i = find(conn);
        if (i >= 0) links_[i].accepted = accepted;
    }

    /** Whether the user accepted the pairing that runs on a connection. */
    bool isAccepted(uint16_t conn) const {
        const int i = find(conn);
        return i >= 0 && links_[i].accepted;
    }

    /** The security procedure on a connection completes; its keys are stored next. */
    void begin(uint16_t conn) { completing_ = find(conn); }

    /**
     * The security procedure on a connection ended.
     * \return true if a record of the link was refused
     */
    bool end(uint16_t conn) {
        const int i = find(conn);
        if (i < 0) return false;
        if (completing_ == i) completing_ = -1;
        links_[i].accepted = false;
        return links_[i].refused;
    }

    /** Slot of the connection whose pairing completes, or -1. */
    int completing() const { return completing_; }

    /**
     * Whether a security record may be stored.
     * \param acceptable The caller's check of the record against the pairing
     * \param addr Identity address the record is for
     */
    bool admit(bool acceptable, const uint8_t addr[6], uint8_t addrType) {
        if (completing_ < 0) return false;
        Link& l = links_[completing_];
        if (acceptable && l.accepted && !l.refused) return true;
        l.refused = true;
        std::memcpy(l.claimed, addr, sizeof(l.claimed));
        l.claimedType = addrType;
        return false;
    }

    /** Whether the peer of a slot connected to this device. */
    bool isPeripheral(size_t slot) const { return slot < Links && links_[slot].peripheral; }

    /** Whether a connected link was refused a bond under this address. */
    bool isRefusedPeer(const uint8_t addr[6], uint8_t addrType) const {
        for (const auto& l : links_) {
            if (l.used && l.refused && l.claimedType == addrType &&
                std::memcmp(l.claimed, addr, sizeof(l.claimed)) == 0) {
                return true;
            }
        }
        return false;
    }

    /**
     * The connection carries a badge pairing or is encrypted as a badge: until
     * it drops it never counts as a host.
     */
    void noteBadge(uint16_t conn) {
        const int i = find(conn);
        if (i >= 0) links_[i].badge = true;
    }

    /** Whether noteBadge() was called for the connection of a slot. */
    bool isBadge(size_t slot) const { return slot < Links && links_[slot].badge; }

    /** Whether the peer address and bonded state of a connection can be trusted. */
    bool isTrusted(uint16_t conn) const {
        const int i = find(conn);
        return i >= 0 && !links_[i].refused;
    }

    /** Whether a connection may count as a host. */
    bool mayBeHost(uint16_t conn) const {
        const int i = find(conn);
        return i >= 0 && !links_[i].refused && !links_[i].badge;
    }

private:
    struct Link {
        bool used = false;
        bool peripheral = false;
        bool accepted = false;
        bool refused = false;
        bool badge = false;
        uint16_t conn = 0;
        uint8_t claimed[6] = {};
        uint8_t claimedType = 0;
    };

    int find(uint16_t conn) const {
        for (size_t i = 0; i < Links; ++i) {
            if (links_[i].used && links_[i].conn == conn) return static_cast<int>(i);
        }
        return -1;
    }

    Link links_[Links];
    int completing_ = -1;
};

}  // namespace cdc::hal
