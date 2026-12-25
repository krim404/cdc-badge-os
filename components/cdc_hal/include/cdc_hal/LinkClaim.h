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
    uint32_t ageMs = 0;      ///< Time since the connect
};

/**
 * Picks the connection that gives its slot to an own connect: the oldest
 * incoming one that is neither encrypted nor bonded nor in use.
 *
 * \param minAgeMs Younger connections keep their slot
 * \return Index into \p links, or -1 when every connection stays
 */
template <size_t N>
int oldestStrangerLink(const LinkClaim (&links)[N], uint32_t minAgeMs) {
    int oldest = -1;
    for (size_t i = 0; i < N; ++i) {
        const LinkClaim& l = links[i];
        if (!l.incoming || l.encrypted || l.bonded || l.inUse || l.ageMs < minAgeMs) continue;
        if (oldest < 0 || l.ageMs > links[oldest].ageMs) oldest = static_cast<int>(i);
    }
    return oldest;
}

}  // namespace cdc::hal
