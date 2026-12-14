/**
 * \file FrameCodec.cpp
 * \brief Converts the panel framebuffer to the DBG SCREEN wire layout.
 */

#include "FrameCodec.h"

#include <cstring>

namespace cdc::agent_debug {

/** \brief Physical panel geometry (portrait, before rotation). */
static constexpr uint16_t kPhysWidth = kFrameHeight;
static constexpr uint16_t kPhysStride = kPhysWidth / 8;

static constexpr uint8_t kMsbMask = 0x80;

void toLogical(const uint8_t* phys, uint8_t* out) {
    std::memset(out, 0, kFrameBytes);
    for (uint16_t y = 0; y < kFrameHeight; ++y) {
        const uint16_t px = static_cast<uint16_t>(kPhysWidth - 1 - y);
        const uint8_t physMask = static_cast<uint8_t>(kMsbMask >> (px % 8));
        for (uint16_t x = 0; x < kFrameWidth; ++x) {
            if (phys[px / 8 + x * kPhysStride] & physMask) {
                out[y * kFrameStride + x / 8] |= static_cast<uint8_t>(kMsbMask >> (x % 8));
            }
        }
    }
}

}  // namespace cdc::agent_debug
