#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace cdc::hal {

/**
 * Known badges: the bonds of badge-to-badge transfer peers, apart from the
 * host bonds. A badge pairing stores its keys here as a pending entry; the
 * first transfer that succeeds over it commits the entry, and a pending entry
 * ends with its link. A commit beyond \p Capacity known badges evicts the one
 * whose last commit is the oldest.
 *
 * The last sighting of a known badge (scan, background search or transfer) is
 * kept in RAM only, in seconds of a monotonic clock the owner supplies.
 *
 * Every operation that changes what a committed entry persists returns the
 * slot index the owner writes back (\ref slot) or erases; -1 means nothing
 * to persist. Free of BLE stack types; not thread-safe, the owner serializes
 * access.
 *
 * \tparam Sec Security record of the stack, trivially copyable
 * \tparam Capacity Committed known badges kept
 * \tparam Pending Links that may carry a badge pairing at the same time
 */
template <typename Sec, size_t Capacity, size_t Pending>
class KnownBadgeTable {
public:
    static constexpr size_t kSlots = Capacity + Pending;
    static constexpr size_t kNameSize = 32;

    /** Which of the two security records of a bond. */
    enum class SecKind : uint8_t { OUR = 0, PEER = 1 };

    /** Bits of Record::flags. */
    static constexpr uint8_t kUsed = 1u << 0;
    static constexpr uint8_t kCommitted = 1u << 1;
    static constexpr uint8_t kHasOur = 1u << 2;
    static constexpr uint8_t kHasPeer = 1u << 3;

    /** One slot; a committed slot is persisted as this record. */
    struct Record {
        uint8_t  addr[6];
        uint8_t  addrType;
        uint8_t  flags;
        char     name[kNameSize];  ///< UTF-8 as received, untrusted
        int64_t  lastSeen;         ///< Seconds since the epoch, 0 while the clock was unset
        uint32_t order;            ///< Commit sequence number, larger is more recent
        Sec      sec[2];           ///< Indexed by SecKind
    };

    /** Result of writeSec(). */
    enum class WriteResult : uint8_t {
        NOT_BADGE,  ///< Neither a known badge nor a link with a badge pairing
        STORED,     ///< Record stored
        FULL,       ///< No free slot for a new pending entry
    };

    /** Slots touched by commit(). */
    struct CommitResult {
        int slot = -1;     ///< Committed entry, -1 if the address has none
        int evicted = -1;  ///< Known badge evicted to make room, -1 if none
    };

    /** Forget every entry, pairing mark and sighting. */
    void clear() {
        std::memset(slots_, 0, sizeof(slots_));
        std::memset(marks_, 0, sizeof(marks_));
        std::memset(sightings_, 0, sizeof(sightings_));
        lastOrder_ = 0;
    }

    /**
     * Record a sighting of a committed known badge.
     * \param nowS Monotonic seconds
     * \return false if the address is no committed known badge
     */
    bool sight(const uint8_t addr[6], uint8_t addrType, uint32_t nowS) {
        const int i = find(addr, addrType);
        if (i < 0 || !(slots_[i].flags & kCommitted)) return false;
        sightings_[i].valid = true;
        sightings_[i].atS = nowS;
        return true;
    }

    /** Whether the known badge in a slot was sighted less than \p windowS seconds before \p nowS. */
    bool sightedWithin(size_t i, uint32_t nowS, uint32_t windowS) const {
        return isCommitted(i) && sightings_[i].valid && nowS - sightings_[i].atS < windowS;
    }

    /**
     * Mark a link as a badge pairing: the bond it creates is stored here.
     * A previous mark of the same link ends first (\ref unmarkPairing).
     * \param link Link index below \p Pending
     */
    void markPairing(size_t link, const uint8_t addr[6], uint8_t addrType) {
        if (link >= Pending) return;
        unmarkPairing(link);
        marks_[link].used = true;
        std::memcpy(marks_[link].addr, addr, 6);
        marks_[link].addrType = addrType;
    }

    /**
     * End the badge pairing mark of a link and drop the pending entry of its
     * peer, if the peer has one.
     * \return true if a pending entry was dropped
     */
    bool unmarkPairing(size_t link) {
        if (link >= Pending || !marks_[link].used) return false;
        marks_[link].used = false;
        const int i = find(marks_[link].addr, marks_[link].addrType);
        if (i < 0 || (slots_[i].flags & kCommitted)) return false;
        freeSlotAt(static_cast<size_t>(i));
        return true;
    }

    /** Whether an address has an entry, pending or committed, or a badge pairing mark. */
    bool isBadge(const uint8_t addr[6], uint8_t addrType) const {
        return find(addr, addrType) >= 0 || marked(addr, addrType);
    }

    /**
     * Name of a committed known badge.
     * \param name Receives the stored name, may be nullptr
     * \return false if the address is no committed known badge
     */
    bool knownName(const uint8_t addr[6], uint8_t addrType, char* name, size_t size) const {
        const int i = find(addr, addrType);
        if (i < 0 || !(slots_[i].flags & kCommitted)) return false;
        copyName(name, size, slots_[i].name);
        return true;
    }

    /** \return false if the address has no such record */
    bool readSec(SecKind kind, const uint8_t addr[6], uint8_t addrType, Sec* out) const {
        const int i = find(addr, addrType);
        if (i < 0 || !(slots_[i].flags & hasBit(kind))) return false;
        *out = slots_[i].sec[index(kind)];
        return true;
    }

    /**
     * Store a security record of an entry, or of a link with a badge pairing
     * mark, which then gets a pending entry.
     * \param persistSlot Set to the slot to persist when a committed entry changed, else -1
     */
    WriteResult writeSec(SecKind kind, const uint8_t addr[6], uint8_t addrType, const Sec& sec,
                         int* persistSlot) {
        *persistSlot = -1;
        int i = find(addr, addrType);
        if (i < 0) {
            if (!marked(addr, addrType)) return WriteResult::NOT_BADGE;
            i = freeSlot();
            if (i < 0) return WriteResult::FULL;
            freeSlotAt(static_cast<size_t>(i));
            Record& r = slots_[i];
            r.flags = kUsed;
            std::memcpy(r.addr, addr, 6);
            r.addrType = addrType;
        }
        Record& r = slots_[i];
        r.sec[index(kind)] = sec;
        r.flags |= hasBit(kind);
        if (r.flags & kCommitted) *persistSlot = i;
        return WriteResult::STORED;
    }

    /**
     * Delete a security record. An entry left without records is removed.
     * \param persistSlot Set to the slot to persist or erase when a committed entry changed, else -1
     * \return false if the address has no such record
     */
    bool deleteSec(SecKind kind, const uint8_t addr[6], uint8_t addrType, int* persistSlot) {
        *persistSlot = -1;
        const int i = find(addr, addrType);
        if (i < 0 || !(slots_[i].flags & hasBit(kind))) return false;
        Record& r = slots_[i];
        const bool committed = (r.flags & kCommitted) != 0;
        r.flags &= static_cast<uint8_t>(~hasBit(kind));
        std::memset(&r.sec[index(kind)], 0, sizeof(Sec));
        if (!(r.flags & (kHasOur | kHasPeer))) freeSlotAt(static_cast<size_t>(i));
        if (committed) *persistSlot = i;
        return true;
    }

    /**
     * Commit the entry of an address after a successful transfer: a pending
     * entry becomes a known badge named \p name, a known badge keeps its name
     * unless it has none. Both get \p nowS as last seen and the newest order.
     */
    CommitResult commit(const uint8_t addr[6], uint8_t addrType, const char* name, int64_t nowS) {
        CommitResult res;
        const int i = find(addr, addrType);
        if (i < 0 || !(slots_[i].flags & kHasOur) || !(slots_[i].flags & kHasPeer)) return res;
        Record& r = slots_[i];
        if (!(r.flags & kCommitted) && committedCount() >= Capacity) {
            res.evicted = oldestCommitted();
            if (res.evicted >= 0) freeSlotAt(static_cast<size_t>(res.evicted));
        }
        r.flags |= kCommitted;
        if (r.name[0] == '\0') copyName(r.name, sizeof(r.name), name ? name : "");
        r.lastSeen = nowS;
        r.order = ++lastOrder_;
        res.slot = i;
        return res;
    }

    /**
     * Remove the entry of an address, pending or committed.
     * \return Slot to erase from persistence, -1 if the address had no committed entry
     */
    int erase(const uint8_t addr[6], uint8_t addrType) {
        const int i = find(addr, addrType);
        if (i < 0) return -1;
        const bool committed = (slots_[i].flags & kCommitted) != 0;
        freeSlotAt(static_cast<size_t>(i));
        return committed ? i : -1;
    }

    /**
     * Take a persisted record into a slot. A record that is not a committed
     * entry with both security records is refused.
     * \return false if refused
     */
    bool load(size_t slot, const Record& rec) {
        const uint8_t need = kUsed | kCommitted | kHasOur | kHasPeer;
        if (slot >= kSlots || (rec.flags & need) != need || find(rec.addr, rec.addrType) >= 0) {
            return false;
        }
        slots_[slot] = rec;
        slots_[slot].name[kNameSize - 1] = '\0';
        if (rec.order > lastOrder_) lastOrder_ = rec.order;
        return true;
    }

    /** Slot content, for persistence; its kCommitted bit says whether it is persisted. */
    const Record& slot(size_t i) const { return slots_[i]; }

    /** Whether a slot holds a committed known badge. */
    bool isCommitted(size_t i) const { return i < kSlots && (slots_[i].flags & kCommitted); }

    /**
     * Committed known badges, most recently seen first.
     * \param out Receives slot indices
     * \return Number written
     */
    size_t byRecency(size_t* out, size_t max) const {
        size_t sorted[kSlots];
        size_t n = 0;
        for (size_t i = 0; i < kSlots; ++i) {
            if (!isCommitted(i)) continue;
            size_t at = n++;
            while (at > 0 && slots_[sorted[at - 1]].order < slots_[i].order) {
                sorted[at] = sorted[at - 1];
                --at;
            }
            sorted[at] = i;
        }
        if (n > max) n = max;
        for (size_t i = 0; i < n; ++i) out[i] = sorted[i];
        return n;
    }

    /** Number of committed known badges. */
    size_t committedCount() const {
        size_t n = 0;
        for (size_t i = 0; i < kSlots; ++i) {
            if (isCommitted(i)) ++n;
        }
        return n;
    }

private:
    struct Mark {
        bool    used;
        uint8_t addr[6];
        uint8_t addrType;
    };

    struct Sighting {
        bool     valid;
        uint32_t atS;
    };

    void freeSlotAt(size_t i) {
        std::memset(&slots_[i], 0, sizeof(Record));
        sightings_[i] = Sighting{};
    }

    static uint8_t hasBit(SecKind kind) { return kind == SecKind::OUR ? kHasOur : kHasPeer; }
    static size_t index(SecKind kind) { return static_cast<size_t>(kind); }

    static void copyName(char* dst, size_t size, const char* src) {
        if (!dst || size == 0) return;
        std::strncpy(dst, src, size - 1);
        dst[size - 1] = '\0';
    }

    static bool sameAddr(const uint8_t a[6], uint8_t aType, const uint8_t b[6], uint8_t bType) {
        return aType == bType && std::memcmp(a, b, 6) == 0;
    }

    int find(const uint8_t addr[6], uint8_t addrType) const {
        for (size_t i = 0; i < kSlots; ++i) {
            if ((slots_[i].flags & kUsed) && sameAddr(slots_[i].addr, slots_[i].addrType, addr, addrType)) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    bool marked(const uint8_t addr[6], uint8_t addrType) const {
        for (const auto& m : marks_) {
            if (m.used && sameAddr(m.addr, m.addrType, addr, addrType)) return true;
        }
        return false;
    }

    int freeSlot() const {
        for (size_t i = 0; i < kSlots; ++i) {
            if (!(slots_[i].flags & kUsed)) return static_cast<int>(i);
        }
        return -1;
    }

    int oldestCommitted() const {
        int oldest = -1;
        for (size_t i = 0; i < kSlots; ++i) {
            if (!isCommitted(i)) continue;
            if (oldest < 0 || slots_[i].order < slots_[oldest].order) oldest = static_cast<int>(i);
        }
        return oldest;
    }

    Record   slots_[kSlots] = {};
    Mark     marks_[Pending] = {};
    Sighting sightings_[kSlots] = {};
    uint32_t lastOrder_ = 0;  ///< Order of the newest commit; all zero is the empty table.
};

}  // namespace cdc::hal
