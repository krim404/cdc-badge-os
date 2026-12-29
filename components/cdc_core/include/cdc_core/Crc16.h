/**
 * \file Crc16.h
 * \brief CRC16 of the Yubico OTP formats (ISO 13239, yubico-c ykcrc.c).
 */
#pragma once

#include <cstddef>
#include <cstdint>

namespace cdc::core {

/// crc16() over data followed by its complemented CRC, little endian.
inline constexpr uint16_t CRC16_RESIDUAL = 0xF0B8;

/** \brief CRC16 with polynomial 0x8408 (reflected) and initial value 0xFFFF, not complemented. */
inline uint16_t crc16(const uint8_t* data, size_t len) {
    constexpr uint16_t kInit = 0xFFFF;
    constexpr uint16_t kPolyReflected = 0x8408;
    uint16_t crc = kInit;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            const int lsb = crc & 1;
            crc >>= 1;
            if (lsb) crc ^= kPolyReflected;
        }
    }
    return crc;
}

}  // namespace cdc::core
