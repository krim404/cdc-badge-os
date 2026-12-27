#pragma once

#include "cdc_hal/IWifiController.h"
#include <cstdint>
#include <cstring>

namespace cdc::hal {

/** \brief True if two scan results belong to one network: same SSID and security type. */
inline bool isSameNetwork(const WifiScanResult& a, const WifiScanResult& b) {
    return a.security == b.security && std::strcmp(a.ssid, b.ssid) == 0;
}

/**
 * \brief The strongest scan results, strongest first, collected one by one in
 *        caller-provided storage. A full table drops its weakest entry.
 */
class WifiScanTable {
public:
    /**
     * \param entries Storage of \p capacity entries.
     * \param mergeNetworks Keep one entry per network (isSameNetwork()), its
     *        strongest access point.
     */
    WifiScanTable(WifiScanResult* entries, uint8_t capacity, bool mergeNetworks)
        : entries_(entries), capacity_(capacity), mergeNetworks_(mergeNetworks) {}

    void clear() { count_ = 0; }
    uint8_t count() const { return count_; }

    void add(const WifiScanResult& result) {
        uint8_t slot = count_;
        if (mergeNetworks_) {
            for (slot = 0; slot < count_ && !isSameNetwork(entries_[slot], result); ++slot) {}
        }
        if (slot == count_) {
            if (count_ < capacity_) {
                ++count_;
            } else {
                --slot;
                if (entries_[slot].rssi >= result.rssi) return;
            }
        } else if (entries_[slot].rssi >= result.rssi) {
            return;
        }
        for (; slot > 0 && entries_[slot - 1].rssi < result.rssi; --slot) {
            entries_[slot] = entries_[slot - 1];
        }
        entries_[slot] = result;
    }

    /** \brief Copies up to \p maxResults entries. \return Number of entries copied. */
    uint8_t copyTo(WifiScanResult* out, uint8_t maxResults) const {
        const uint8_t n = count_ < maxResults ? count_ : maxResults;
        std::memcpy(out, entries_, n * sizeof(WifiScanResult));
        return n;
    }

private:
    WifiScanResult* entries_;
    uint8_t capacity_;
    bool mergeNetworks_;
    uint8_t count_ = 0;
};

}  // namespace cdc::hal
