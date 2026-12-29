#pragma once

/**
 * \file PeerHoldTable.h
 * \brief Pure rule of an open peer list (beacon scan, send picker): a badge
 *        stays listed between scans until it ages out.
 */

#include "cdc_msg/MessageTypes.h"

#include <array>
#include <cstdint>
#include <cstring>

namespace cdc::msg {

/// A listed badge stays this long after its latest packet: two send picker
/// scan bursts, so a badge that advertises slowly stays listed between them.
inline constexpr uint32_t kPeerHoldMs = 12000;
/// Badges one peer list holds.
inline constexpr uint8_t kPeerHoldCapacity = 12;
/// A new badge takes a place of the full list only if it is this much stronger.
inline constexpr int kPeerReplaceDb = 6;

/**
 * \brief Badges the scans of one open peer list found, in the order they first
 *        appeared. Each entry keeps the name, signal and time of its latest
 *        sighting and leaves the list kPeerHoldMs after it.
 *
 * Times are monotonic milliseconds and may wrap. Not thread safe; the owner
 * serializes access.
 */
class PeerHoldTable {
public:
    /// \brief Empties the list.
    void clear() { count_ = 0; }

    /**
     * \brief Records a sighting at \p p.lastSeenMs. An older sighting of a
     *        listed badge changes nothing. A new badge is appended; with the
     *        list full it replaces the weakest badge if it is at least
     *        kPeerReplaceDb stronger, so the list keeps the nearest badges.
     */
    void update(const PeerInfo& p) {
        for (uint8_t i = 0; i < count_; ++i) {
            PeerInfo& e = peers_[i];
            if (e.addrType != p.addrType || std::memcmp(e.addr, p.addr, sizeof(e.addr)) != 0) continue;
            if (static_cast<int32_t>(p.lastSeenMs - e.lastSeenMs) >= 0) e = p;
            return;
        }
        if (count_ < kPeerHoldCapacity) {
            peers_[count_++] = p;
            return;
        }
        uint8_t weakest = 0;
        for (uint8_t i = 1; i < count_; ++i) {
            if (peers_[i].rssi < peers_[weakest].rssi) weakest = i;
        }
        if (p.rssi >= peers_[weakest].rssi + kPeerReplaceDb) peers_[weakest] = p;
    }

    /// \brief Drops every badge whose latest sighting is more than kPeerHoldMs before \p nowMs.
    void expire(uint32_t nowMs) {
        uint8_t kept = 0;
        for (uint8_t i = 0; i < count_; ++i) {
            if (static_cast<int32_t>(nowMs - peers_[i].lastSeenMs) > static_cast<int32_t>(kPeerHoldMs)) {
                continue;
            }
            if (kept != i) peers_[kept] = peers_[i];
            ++kept;
        }
        count_ = kept;
    }

    /// \brief Copies up to \p maxPeers listed badges into \p out. \return count.
    uint8_t copy(PeerInfo* out, uint8_t maxPeers) const {
        const uint8_t n = count_ < maxPeers ? count_ : maxPeers;
        for (uint8_t i = 0; i < n; ++i) out[i] = peers_[i];
        return n;
    }

    /// \return listed badges.
    uint8_t count() const { return count_; }

private:
    std::array<PeerInfo, kPeerHoldCapacity> peers_{};
    uint8_t count_ = 0;
};

}  // namespace cdc::msg
