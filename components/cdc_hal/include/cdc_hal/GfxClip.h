/**
 * \file GfxClip.h
 * \brief Adafruit-GFX line and fill primitives clipped to the target.
 *
 * Adafruit-GFX steps `int16_t` counters pixel by pixel through the whole
 * shape, inside the target or not. Its loops do not end for coordinates at
 * the `int16_t` limits. The functions here compute in 32 bits and visit only
 * pixels inside the target, so a call costs at most one pixel call per
 * target pixel (one per line step for a diagonal line).
 */

#pragma once

#include <cstdint>
#include <utility>

#include <Adafruit_GFX.h>

namespace cdc::hal::gfx {

/**
 * Largest coordinate magnitude handed to Adafruit-GFX shape functions that
 * have no clipped variant. Sums and differences of two such values fit in
 * `int16_t`.
 */
constexpr int32_t COORD_LIMIT = 16383;

/** \return `v` limited to `[-COORD_LIMIT, COORD_LIMIT]`. */
int16_t clampCoord(int32_t v);

/**
 * Draws the line from (x0, y0) to (x1, y1), both ends included, with the
 * pixels `Adafruit_GFX::writeLine` would set inside the target.
 */
void drawLine(Adafruit_GFX& gfx, int32_t x0, int32_t y0, int32_t x1, int32_t y1,
              uint16_t color);

/**
 * Fills columns `x .. x + w - 1` (none for `w <= 0`), each from row `y` to
 * row `y + h - 1` inclusive, like `Adafruit_GFX::fillRect`.
 */
void fillRect(Adafruit_GFX& gfx, int32_t x, int32_t y, int32_t w, int32_t h,
              uint16_t color);

/** Fills the triangle with every coordinate passed through clampCoord(). */
void fillTriangle(Adafruit_GFX& gfx, int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                  int32_t x2, int32_t y2, uint16_t color);

/**
 * GFX target whose virtual line and fill primitives use the clipped
 * functions above. Every Adafruit-GFX shape except fillTriangle() reaches
 * the target through them or through drawPixel().
 *
 * \tparam Base Adafruit_GFX or a display driver derived from it.
 */
template <class Base>
class ClippedGfx : public Base {
public:
    using Base::Base;

    /**
     * Constructs a display driver that derives virtually from Adafruit_GFX.
     * \param w Width of the GFX target in pixels.
     * \param h Height of the GFX target in pixels.
     * \param args Arguments of the driver constructor.
     */
    template <typename... Args>
    ClippedGfx(int16_t w, int16_t h, Args&&... args)
        : Adafruit_GFX(w, h), Base(std::forward<Args>(args)...) {}

    void drawLine(int16_t x0, int16_t y0, int16_t x1, int16_t y1, uint16_t color) override {
        gfx::drawLine(*this, x0, y0, x1, y1, color);
    }

    void drawFastHLine(int16_t x, int16_t y, int16_t w, uint16_t color) override {
        gfx::drawLine(*this, x, y, int32_t{x} + w - 1, y, color);
    }

    void drawFastVLine(int16_t x, int16_t y, int16_t h, uint16_t color) override {
        gfx::drawLine(*this, x, y, x, int32_t{y} + h - 1, color);
    }

    void fillRect(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t color) override {
        gfx::fillRect(*this, x, y, w, h, color);
    }
};

}  // namespace cdc::hal::gfx
