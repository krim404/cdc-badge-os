#pragma once

#include <cstddef>
#include <cstdint>

namespace cdc::mod_gpg {

/// CRC-24 of the ASCII armor checksum line, RFC 4880 section 6.1.
inline uint32_t crc24(const uint8_t* data, size_t len)
{
    constexpr uint32_t kCrc24Init = 0x00B704CEu;
    constexpr uint32_t kCrc24Poly = 0x01864CFBu;
    constexpr uint32_t kCrc24Carry = 0x01000000u;
    constexpr uint32_t kCrc24Mask = 0x00FFFFFFu;
    uint32_t crc = kCrc24Init;
    for (size_t i = 0; i < len; ++i) {
        crc ^= static_cast<uint32_t>(data[i]) << 16;
        for (int b = 0; b < 8; ++b) {
            crc <<= 1;
            if (crc & kCrc24Carry) crc ^= kCrc24Poly;
        }
    }
    return crc & kCrc24Mask;
}

} // namespace cdc::mod_gpg
