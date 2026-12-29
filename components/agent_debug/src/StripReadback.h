/**
 * \file StripReadback.h
 * \brief Compares a strip frame read back by the RMT receiver with its pixels.
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace cdc::agent_debug {

/** \brief Ticks per microsecond of the receiver. */
inline constexpr uint32_t kStripTicksPerUs = 10;
/** \brief High time in ticks above which a bit is a one (0.3 us and 0.9 us are sent). */
inline constexpr uint32_t kStripOneTicks = 6;
inline constexpr size_t kStripBitsPerByte = 8;
inline constexpr size_t kStripRgbBytes = 3;

/** \brief Symbols, one per bit, of a frame of \p pixels pixels. */
constexpr size_t stripSymbols(size_t pixels, bool hasWhite) {
    return pixels * (hasWhite ? kStripRgbBytes + 1 : kStripRgbBytes) * kStripBitsPerByte;
}

/** \brief Channel byte \p index of the frame on the wire: green, red, blue, then white, which is 0. */
inline uint8_t stripWireByte(const uint8_t* rgb, size_t index, bool hasWhite) {
    static constexpr size_t kWireToRgb[kStripRgbBytes] = {1, 0, 2};
    const size_t perPixel = hasWhite ? kStripRgbBytes + 1 : kStripRgbBytes;
    const size_t channel = index % perPixel;
    if (channel >= kStripRgbBytes) return 0;
    return rgb[index / perPixel * kStripRgbBytes + kWireToRgb[channel]];
}

/** \brief Result of one comparison. */
struct StripReadback {
    size_t wrongBits = 0;   ///< Bits that differ or are missing
    size_t firstWrong = 0;  ///< Index of the first of them, the frame length without one
};

/**
 * \brief Compares received RMT symbols with the pixels sent.
 * \param symbols RMT symbol words; bits 0 to 14 hold the high time in ticks.
 * \param received Number of symbols received.
 */
inline StripReadback compareStrip(const uint32_t* symbols, size_t received, const uint8_t* rgb,
                                  size_t pixels, bool hasWhite) {
    static constexpr uint32_t kDurationMask = 0x7FFF;
    const size_t expected = stripSymbols(pixels, hasWhite);
    StripReadback result;
    result.firstWrong = expected;
    for (size_t i = 0; i < expected; ++i) {
        const uint8_t byte = stripWireByte(rgb, i / kStripBitsPerByte, hasWhite);
        const bool sent = (byte >> (kStripBitsPerByte - 1 - i % kStripBitsPerByte)) & 1;
        if (i < received && ((symbols[i] & kDurationMask) > kStripOneTicks) == sent) continue;
        if (result.wrongBits++ == 0) result.firstWrong = i;
    }
    return result;
}

}  // namespace cdc::agent_debug
