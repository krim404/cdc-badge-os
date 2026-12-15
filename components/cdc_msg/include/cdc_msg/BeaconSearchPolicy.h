#pragma once

/**
 * \file BeaconSearchPolicy.h
 * \brief Pure rules of the background beacon search: the search schedule and
 *        the table of badges seen.
 */

#include "cdc_msg/MessageTypes.h"

#include <array>
#include <cstdint>
#include <cstring>

namespace cdc::msg {

/// Period of the background search in seconds; every search window starts on
/// a wall-clock multiple of it, so badges with a set clock search together.
inline constexpr uint32_t kBeaconSearchPeriodS = 30;
/// Length of one background scan window in milliseconds.
inline constexpr uint32_t kBeaconSearchWindowMs = 5000;
/// A badge counts as new when it was not seen for this many seconds.
inline constexpr uint32_t kBeaconNewAfterS = 3600;
/// Badges the seen table holds: one full scan result table
/// (IBluetoothController::MAX_SCAN_RESULTS). When it is full, the badge seen
/// longest ago makes room.
inline constexpr uint8_t kBeaconSeenCapacity = 64;

/**
 * \brief Search slot of a wall-clock time: the number of the search period it
 *        falls in. A search runs once per slot.
 * \param nowUs Wall-clock time in microseconds since the epoch; an unset or
 *        negative clock works too.
 */
constexpr int64_t beaconSearchSlot(int64_t nowUs) {
    constexpr int64_t periodUs = static_cast<int64_t>(kBeaconSearchPeriodS) * 1000000;
    return nowUs >= 0 ? nowUs / periodUs : -((-nowUs + periodUs - 1) / periodUs);
}

/**
 * \brief Badges seen by the background search, keyed by their Bluetooth
 *        address, with the time and name of the last sighting.
 *
 * Times are monotonic seconds. Not thread safe; the owner serializes access.
 */
class BeaconSeenTable {
public:
    /**
     * \brief Records a sighting.
     * \param addr Bluetooth address of the badge (6 bytes).
     * \param name Advertised name, untrusted; stored as received, truncated.
     * \param nowS Monotonic time in seconds.
     * \return true if the badge is new: not seen within kBeaconNewAfterS.
     */
    bool observe(const uint8_t addr[6], const char* name, uint32_t nowS) {
        Entry* slot = find(addr);
        const bool isNew = !slot || nowS - slot->lastSeenS >= kBeaconNewAfterS;
        if (!slot) slot = freeOrOldest();
        slot->used = true;
        std::memcpy(slot->addr, addr, sizeof(slot->addr));
        std::strncpy(slot->name, name ? name : "", sizeof(slot->name) - 1);
        slot->name[sizeof(slot->name) - 1] = '\0';
        slot->lastSeenS = nowS;
        return isNew;
    }

    /**
     * \brief Number of badges seen within kBeaconNewAfterS. Frees the entries
     *        of older sightings.
     * \param nowS Monotonic time in seconds.
     */
    uint8_t countRecent(uint32_t nowS) {
        uint8_t n = 0;
        for (Entry& e : entries_) {
            if (!e.used) continue;
            if (nowS - e.lastSeenS >= kBeaconNewAfterS) {
                e.used = false;
            } else {
                ++n;
            }
        }
        return n;
    }

    /// \brief Forgets every badge.
    void clear() {
        for (Entry& e : entries_) e.used = false;
    }

private:
    struct Entry {
        bool     used = false;
        uint8_t  addr[6] = {};
        char     name[kNameBufSize] = {};
        uint32_t lastSeenS = 0;
    };

    Entry* find(const uint8_t addr[6]) {
        for (Entry& e : entries_) {
            if (e.used && std::memcmp(e.addr, addr, sizeof(e.addr)) == 0) return &e;
        }
        return nullptr;
    }

    Entry* freeOrOldest() {
        Entry* oldest = &entries_[0];
        for (Entry& e : entries_) {
            if (!e.used) return &e;
            if (e.lastSeenS < oldest->lastSeenS) oldest = &e;
        }
        return oldest;
    }

    std::array<Entry, kBeaconSeenCapacity> entries_{};
};

}  // namespace cdc::msg
