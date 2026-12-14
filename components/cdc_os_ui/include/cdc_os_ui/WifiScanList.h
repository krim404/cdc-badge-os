/**
 * \file
 * \brief Network list of the WiFi setup scan.
 */

#pragma once

#include "cdc_core/Cp437.h"
#include "cdc_hal/IWifiController.h"

#include <cstdint>
#include <cstring>

namespace cdc::ui {

/** \brief One network of the scan list: an SSID with one security type. */
struct WifiItem {
    char ssid[sizeof(hal::WifiScanResult::ssid)];   ///< SSID bytes as received
    char label[sizeof(hal::WifiScanResult::ssid)];  ///< SSID as display-safe CP437
    int8_t rssi;                                    ///< strongest signal seen, dBm
    hal::WifiSecurity security;
};

/**
 * \brief Collects scan results into one item per pair of SSID and security
 *        type. Each item keeps the strongest signal seen. Results with an empty
 *        SSID are skipped.
 * \param raw Scan results.
 * \param rawCount Number of entries in \p raw.
 * \param out Item storage.
 * \param cap Capacity of \p out.
 * \return Number of items written, at most \p cap.
 */
inline uint8_t mergeWifiScanResults(const hal::WifiScanResult* raw, uint8_t rawCount,
                                    WifiItem* out, uint8_t cap)
{
    uint8_t count = 0;
    for (uint8_t i = 0; i < rawCount; ++i) {
        const hal::WifiScanResult& r = raw[i];
        if (r.ssid[0] == '\0') continue;
        WifiItem* item = nullptr;
        for (uint8_t j = 0; j < count && !item; ++j) {
            if (out[j].security == r.security && std::strcmp(out[j].ssid, r.ssid) == 0) {
                item = &out[j];
            }
        }
        if (item) {
            if (r.rssi > item->rssi) item->rssi = r.rssi;
            continue;
        }
        if (count == cap) continue;
        item = &out[count++];
        std::strncpy(item->ssid, r.ssid, sizeof(item->ssid) - 1);
        item->ssid[sizeof(item->ssid) - 1] = '\0';
        core::cp437::displaySafe(item->ssid, item->label, sizeof(item->label));
        item->rssi = r.rssi;
        item->security = r.security;
    }
    return count;
}

}  // namespace cdc::ui
