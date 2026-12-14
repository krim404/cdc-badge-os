/**
 * \file BleReservedUuid.h
 * \brief BLE service UUIDs a plugin may never claim, and the manifest UUID
 *        text conversion shared by the capability check and the BLE host API.
 */

#pragma once

#include "HexUtil.h"
#include "cdc_msg/MessageProfile.h"

#include <cstdint>
#include <cstring>
#include <string>

namespace cdc::plugin_manager {

inline constexpr size_t BLE_UUID_BYTES = 16;

/**
 * \brief Converts a manifest UUID ("8-4-4-4-12" hex text, most significant
 *        byte first) to 16 little-endian bytes (BleUuid::from128 order).
 * \return false if the text does not hold 16 hex byte pairs.
 */
inline bool bleUuidFromText(const std::string& text, uint8_t out[BLE_UUID_BYTES])
{
    size_t n = 0;
    for (size_t i = 0; i + 1 < text.size() && n < BLE_UUID_BYTES; ) {
        if (text[i] == '-') { ++i; continue; }
        const int hi = hex_val(text[i]);
        const int lo = hex_val(text[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out[BLE_UUID_BYTES - 1 - n++] = static_cast<uint8_t>((hi << 4) | lo);
        i += 2;
    }
    return n == BLE_UUID_BYTES;
}

/**
 * \brief True for a UUID of the Bluetooth SIG 16-bit range (HID, Device Info,
 *        Battery, GAP, GATT, ...) or of a system 128-bit GATT service: BLE
 *        console (Nordic UART), 2FA challenge-response and message transfer.
 * \param uuid Little-endian UUID bytes.
 */
inline bool bleServiceUuidReserved(const uint8_t uuid[BLE_UUID_BYTES])
{
    static constexpr uint8_t kSigBase[12] = {
        0xFB, 0x34, 0x9B, 0x5F, 0x80, 0x00, 0x00, 0x80, 0x00, 0x10, 0x00, 0x00
    };
    static constexpr uint8_t kNusService[BLE_UUID_BYTES] = {
        0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
        0x93, 0xf3, 0xa3, 0xb5, 0x01, 0x00, 0x40, 0x6e
    };
    static constexpr uint8_t kTwofaCrService[BLE_UUID_BYTES] = {
        0x01, 0x1A, 0x8B, 0x6A, 0x9D, 0x4C, 0x6E, 0x9A,
        0x7A, 0x4D, 0x5D, 0x8B, 0x30, 0x1F, 0x2F, 0x8E
    };
    static constexpr const uint8_t* kSystemServices[] = {
        kNusService, kTwofaCrService, cdc::msg::kMsgServiceUuid
    };
    if (std::memcmp(uuid, kSigBase, sizeof(kSigBase)) == 0 && uuid[14] == 0 && uuid[15] == 0) {
        return true;
    }
    for (const uint8_t* system : kSystemServices) {
        if (std::memcmp(uuid, system, BLE_UUID_BYTES) == 0) return true;
    }
    return false;
}

}  // namespace cdc::plugin_manager
