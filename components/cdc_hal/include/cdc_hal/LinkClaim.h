#pragma once

#include <cstddef>
#include <cstdint>

namespace cdc::hal {

/** What a connection claims its slot with. A default one is no candidate. */
struct LinkClaim {
    bool incoming = false;   ///< The peer connected to the badge
    bool encrypted = false;
    bool bonded = false;     ///< Its peer is a bonded host or a known badge
    bool inUse = false;      ///< It carries an accepted transfer or a pairing waits for the user
    bool waiting = false;    ///< It holds an offer the user has not answered
    uint32_t ageMs = 0;      ///< Time since the connect
};

/// Longest time a waiting offer keeps an unsecured link from giving way.
inline constexpr uint32_t WAITING_LINK_KEEP_MS = 60 * 1000;
/// Time a link from the address of a bonded peer has to become encrypted. An
/// address can be copied, only the key proves the peer.
inline constexpr uint32_t BONDED_LINK_SECURE_MS = 20 * 1000;

/// Whether \p l may give its slot to an own connect.
inline bool isStrangerLink(const LinkClaim& l) {
    if (!l.incoming || l.encrypted || l.inUse) return false;
    if (l.bonded && l.ageMs < BONDED_LINK_SECURE_MS) return false;
    return !l.waiting || l.ageMs >= WAITING_LINK_KEEP_MS;
}

/**
 * Picks the connection that gives its slot to an own connect: the oldest one
 * that isStrangerLink().
 *
 * \param minAgeMs Younger connections keep their slot
 * \return Index into \p links, or -1 when every connection stays
 */
template <size_t N>
int oldestStrangerLink(const LinkClaim (&links)[N], uint32_t minAgeMs) {
    int oldest = -1;
    for (size_t i = 0; i < N; ++i) {
        const LinkClaim& l = links[i];
        if (!isStrangerLink(l) || l.ageMs < minAgeMs) continue;
        if (oldest < 0 || l.ageMs > links[oldest].ageMs) oldest = static_cast<int>(i);
    }
    return oldest;
}

}  // namespace cdc::hal
