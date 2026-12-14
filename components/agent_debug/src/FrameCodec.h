/**
 * \file FrameCodec.h
 * \brief Converts the panel framebuffer to the DBG SCREEN wire layout.
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace cdc::agent_debug {

/** \brief Wire layout: row-major, 1 bit per pixel, MSB = left pixel, 1 = white. */
static constexpr uint16_t kFrameWidth = 296;
static constexpr uint16_t kFrameHeight = 128;
static constexpr uint16_t kFrameStride = kFrameWidth / 8;
static constexpr size_t kFrameBytes = static_cast<size_t>(kFrameStride) * kFrameHeight;

/**
 * \brief Converts the physical panel buffer to the wire layout.
 *
 * The physical buffer is 128 x 296 (16 bytes per row). Logical pixel (x, y)
 * of the rotated screen is physical pixel (127 - y, x). A set bit is white in
 * both layouts.
 *
 * \param phys Physical buffer, kFrameBytes long.
 * \param out Wire buffer, kFrameBytes long.
 */
void toLogical(const uint8_t* phys, uint8_t* out);

}  // namespace cdc::agent_debug
