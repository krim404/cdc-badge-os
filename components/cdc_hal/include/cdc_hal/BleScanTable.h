#pragma once

/**
 * \file BleScanTable.h
 * \brief Devices of one BLE scan: merges the packets of a device and decides
 *        which devices a full table keeps.
 */

#include "cdc_hal/IBluetoothController.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace cdc::hal {

/// One received advertising PDU or scan response.
struct BleScanPacket {
    const uint8_t* mac;  ///< 6 bytes, least significant first
    uint8_t addrType;
    int8_t rssi;
    bool scanResponse;
    const uint8_t* data;  ///< AD structures
    uint8_t len;
    uint32_t nowMs;
};

/**
 * \brief Scan results, one per device address.
 *
 * Signal, time and advertising data follow the latest packet; the advertising
 * data is the one of the advertising PDU, a scan response adds only its name
 * and the badge service. A full table keeps the strongest devices and prefers
 * badges: a badge replaces the weakest other device whatever its signal, and
 * only a stronger badge replaces a badge.
 *
 * Not thread safe; the owner serializes access.
 */
class BleScanTable {
public:
    void clear() { count_ = 0; }
    uint8_t count() const { return count_; }
    uint8_t badgeCount() const {
        uint8_t n = 0;
        for (uint8_t i = 0; i < count_; ++i) n += results_[i].badge ? 1 : 0;
        return n;
    }

    /**
     * \brief Records a packet.
     * \param badgeService 128-bit service UUID that marks a badge.
     */
    void add(const BleScanPacket& p, const uint8_t badgeService[16]) {
        const bool service = BleAdvParser::findServiceUuid128(p.data, p.len, badgeService);
        uint8_t slot = find(p.mac);
        if (slot == count_) {
            slot = freeSlot(p.rssi, service);
            if (slot == kNone) return;
            BleScanResult& r = results_[slot];
            r = {};
            std::memcpy(r.mac, p.mac, sizeof(r.mac));
            snprintf(r.name, sizeof(r.name), "%02X:%02X:%02X:%02X:%02X:%02X", r.mac[5], r.mac[4], r.mac[3],
                     r.mac[2], r.mac[1], r.mac[0]);
            state_[slot] = {};
        }

        BleScanResult& r = results_[slot];
        State& st = state_[slot];
        r.addrType = p.addrType;
        r.rssi = p.rssi;
        r.lastSeenMs = p.nowMs;
        if (p.scanResponse) {
            st.serviceInResponse = service;
        } else {
            st.serviceInPdu = service;
            r.advDataLen = p.len <= sizeof(r.advData) ? p.len : sizeof(r.advData);
            std::memcpy(r.advData, p.data, r.advDataLen);
        }
        r.badge = st.serviceInPdu || st.serviceInResponse;

        // A shortened name never replaces a complete one: a device can send
        // the first in its PDU and the second in its scan response.
        char name[sizeof(r.name)] = {};
        bool complete = false;
        if (BleAdvParser::findName(p.data, p.len, name, sizeof(name), &complete) && name[0] != '\0' &&
            (complete || !st.nameComplete)) {
            std::memcpy(r.name, name, sizeof(r.name));
            st.nameComplete = complete;
        }
    }

    /**
     * \brief Copies up to \p maxResults entries, badges first.
     * \return Number of entries copied.
     */
    uint8_t copyTo(BleScanResult* out, uint8_t maxResults) const {
        uint8_t n = 0;
        for (const bool badges : {true, false}) {
            for (uint8_t i = 0; i < count_ && n < maxResults; ++i) {
                if (results_[i].badge == badges) out[n++] = results_[i];
            }
        }
        return n;
    }

private:
    static constexpr uint8_t kCapacity = IBluetoothController::MAX_SCAN_RESULTS;
    static constexpr uint8_t kNone = 0xFF;

    struct State {
        bool nameComplete = false;       ///< The name is a Complete Local Name
        bool serviceInPdu = false;       ///< The latest advertising PDU names the badge service
        bool serviceInResponse = false;  ///< The latest scan response names it
    };

    uint8_t find(const uint8_t mac[6]) const {
        uint8_t i = 0;
        while (i < count_ && std::memcmp(results_[i].mac, mac, sizeof(results_[i].mac)) != 0) ++i;
        return i;
    }

    /// Slot for a new device, or kNone when the full table keeps its entries.
    uint8_t freeSlot(int8_t rssi, bool badge) {
        if (count_ < kCapacity) return count_++;
        uint8_t weakest = 0;
        for (uint8_t i = 1; i < count_; ++i) {
            const BleScanResult& a = results_[i];
            const BleScanResult& b = results_[weakest];
            if (a.badge != b.badge ? b.badge : a.rssi < b.rssi) weakest = i;
        }
        const BleScanResult& w = results_[weakest];
        const bool replace = badge != w.badge ? badge : rssi > w.rssi;
        return replace ? weakest : kNone;
    }

    std::array<BleScanResult, kCapacity> results_{};
    std::array<State, kCapacity> state_{};
    uint8_t count_ = 0;
};

}  // namespace cdc::hal
