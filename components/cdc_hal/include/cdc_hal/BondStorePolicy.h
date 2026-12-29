#pragma once

/**
 * \file BondStorePolicy.h
 * \brief Pure rule that decides where a security record of a pairing goes.
 */

#include <cstddef>
#include <cstdint>

namespace cdc::hal {

/// Store a security record goes to.
enum class BondTarget : uint8_t {
    REFUSED,      ///< Not stored; the link is refused until it drops
    KNOWN_BADGE,  ///< Known-badge store, without host rights
    HOST,         ///< Host bond store: keyboard and console access
};

/// A security record as the stack hands it over; the address is the peer's claim.
struct BondRecord {
    const uint8_t* addr;  ///< 6 bytes
    uint8_t addrType;
    bool authenticated;
    bool hasIdentityKey;
    bool hostBonded;    ///< The address already has a host bond this pairing did not create
    bool clientDevice;  ///< The address belongs to a device this badge connects to
};

/**
 * Routes a security record while a pairing the user accepted completes; every
 * other record is refused.
 *
 * A link that was marked as a badge pairing once never creates or changes a
 * host bond: its record goes to the known badges, and only for the marked
 * address and without an identity key, or nowhere. Any other link creates a
 * host bond, unless the address belongs to a known badge, or to a client
 * device and the peer connected as a host.
 *
 * \param gate BondGate of the connections; it keeps the refusal
 * \param badges KnownBadgeTable with the marks of the connections
 */
template <typename Gate, typename Badges>
BondTarget routeBond(Gate& gate, const Badges& badges, const BondRecord& rec) {
    const int link = gate.completing();
    if (link < 0) return BondTarget::REFUSED;
    const size_t slot = static_cast<size_t>(link);
    const bool badge = gate.isBadge(slot) || badges.isMarked(slot);
    const bool acceptable =
        rec.authenticated && !rec.hostBonded &&
        (badge ? badges.isMarkedFor(slot, rec.addr, rec.addrType) && !rec.hasIdentityKey
               : !badges.isBadge(rec.addr, rec.addrType) && !(rec.clientDevice && gate.isPeripheral(slot)));
    if (!gate.admit(acceptable, rec.addr, rec.addrType)) return BondTarget::REFUSED;
    return badge ? BondTarget::KNOWN_BADGE : BondTarget::HOST;
}

}  // namespace cdc::hal
