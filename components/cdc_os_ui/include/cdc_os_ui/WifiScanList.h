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

/** \brief List item of a scanned network, with a display-safe label. */
inline WifiItem toWifiItem(const hal::WifiScanResult& network)
{
    WifiItem item = {};
    std::memcpy(item.ssid, network.ssid, sizeof(item.ssid));
    core::cp437::displaySafe(item.ssid, item.label, sizeof(item.label));
    item.rssi = network.rssi;
    item.security = network.security;
    return item;
}

}  // namespace cdc::ui
