#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace cdc::hal {

/**
 * \brief One advertising packet of the tracked address.
 */
struct RssiSample {
    int8_t   rssi;   ///< Signal strength in dBm
    uint32_t ageMs;  ///< Milliseconds between the packet and take()
};

/**
 * \brief RSSI history of one tracked BLE address.
 *
 * Keeps the newest \ref kCapacity packets of the tracked address in a ring;
 * a packet beyond that overwrites the oldest one. Packets of other addresses
 * and packets while no address is tracked are ignored. Times are milliseconds
 * of a monotonic clock the owner supplies; the age computation tolerates its
 * 32-bit wraparound. Free of BLE stack types; not thread-safe, the owner
 * serializes access.
 */
class RssiTrack {
public:
    static constexpr size_t kAddrLen = 6;    ///< Bytes of a BLE address
    static constexpr size_t kCapacity = 32;  ///< Packets kept

    /**
     * \brief Track \p addr from now on; drops every recorded packet.
     */
    void start(const uint8_t addr[kAddrLen]) {
        std::memcpy(addr_, addr, kAddrLen);
        active_ = true;
        clear();
    }

    /**
     * \brief Stop tracking; drops every recorded packet.
     */
    void stop() {
        active_ = false;
        clear();
    }

    /**
     * \brief Record a packet if \p addr is the tracked address.
     * \param addr Address of the packet
     * \param rssi Signal strength in dBm
     * \param nowMs Arrival time
     */
    void record(const uint8_t addr[kAddrLen], int8_t rssi, uint32_t nowMs) {
        if (!active_ || std::memcmp(addr, addr_, kAddrLen) != 0) return;
        size_t slot;
        if (count_ < kCapacity) {
            slot = (head_ + count_) % kCapacity;
            count_++;
        } else {
            slot = head_;
            head_ = (head_ + 1) % kCapacity;
        }
        ring_[slot] = {rssi, nowMs};
    }

    /**
     * \brief Move the oldest recorded packets to \p out, oldest first.
     *
     * Packets beyond \p maxCount stay for the next call.
     * \param out Receives up to \p maxCount samples
     * \param maxCount Capacity of \p out
     * \param nowMs Current time, the reference of RssiSample::ageMs
     * \return Number of samples written
     */
    size_t take(RssiSample* out, size_t maxCount, uint32_t nowMs) {
        const size_t n = (count_ < maxCount) ? count_ : maxCount;
        for (size_t i = 0; i < n; i++) {
            const Entry& e = ring_[(head_ + i) % kCapacity];
            out[i] = {e.rssi, nowMs - e.timestampMs};
        }
        head_ = (head_ + n) % kCapacity;
        count_ -= n;
        return n;
    }

private:
    struct Entry {
        int8_t   rssi;
        uint32_t timestampMs;
    };

    void clear() {
        head_ = 0;
        count_ = 0;
    }

    uint8_t addr_[kAddrLen] = {};
    bool    active_ = false;
    Entry   ring_[kCapacity] = {};
    size_t  head_ = 0;   ///< Index of the oldest packet
    size_t  count_ = 0;  ///< Packets recorded and not yet taken
};

}  // namespace cdc::hal
