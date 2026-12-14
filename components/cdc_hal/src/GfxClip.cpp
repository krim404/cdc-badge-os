/**
 * \file GfxClip.cpp
 * \brief Adafruit-GFX line and fill primitives clipped to the target.
 */

#include "cdc_hal/GfxClip.h"

#include <algorithm>
#include <cstdlib>
#include <utility>

namespace cdc::hal::gfx {

int16_t clampCoord(int32_t v) {
    return static_cast<int16_t>(std::clamp(v, -COORD_LIMIT, COORD_LIMIT));
}

void drawLine(Adafruit_GFX& gfx, int32_t x0, int32_t y0, int32_t x1, int32_t y1,
              uint16_t color) {
    const int32_t width = gfx.width();
    const int32_t height = gfx.height();

    if (y0 == y1) {
        if (y0 < 0 || y0 >= height) return;
        const int32_t last = std::min(std::max(x0, x1), width - 1);
        for (int32_t x = std::max(std::min(x0, x1), int32_t{0}); x <= last; ++x) {
            gfx.drawPixel(static_cast<int16_t>(x), static_cast<int16_t>(y0), color);
        }
        return;
    }
    if (x0 == x1) {
        if (x0 < 0 || x0 >= width) return;
        const int32_t last = std::min(std::max(y0, y1), height - 1);
        for (int32_t y = std::max(std::min(y0, y1), int32_t{0}); y <= last; ++y) {
            gfx.drawPixel(static_cast<int16_t>(x0), static_cast<int16_t>(y), color);
        }
        return;
    }

    // Bresenham stepping of Adafruit_GFX::writeLine.
    const bool steep = std::abs(y1 - y0) > std::abs(x1 - x0);
    if (steep) {
        std::swap(x0, y0);
        std::swap(x1, y1);
    }
    if (x0 > x1) {
        std::swap(x0, x1);
        std::swap(y0, y1);
    }
    const int32_t dx = x1 - x0;
    const int32_t dy = std::abs(y1 - y0);
    const int32_t ystep = (y0 < y1) ? 1 : -1;
    const int32_t last = std::min(x1, (steep ? height : width) - 1);
    int32_t err = dx / 2;
    for (; x0 <= last; ++x0) {
        const int32_t px = steep ? y0 : x0;
        const int32_t py = steep ? x0 : y0;
        if (px >= 0 && px < width && py >= 0 && py < height) {
            gfx.drawPixel(static_cast<int16_t>(px), static_cast<int16_t>(py), color);
        }
        err -= dy;
        if (err < 0) {
            y0 += ystep;
            err += dx;
        }
    }
}

void fillRect(Adafruit_GFX& gfx, int32_t x, int32_t y, int32_t w, int32_t h,
              uint16_t color) {
    const int32_t left = std::max(x, int32_t{0});
    const int32_t right = std::min(x + w, static_cast<int32_t>(gfx.width()));
    const int32_t top = std::max(std::min(y, y + h - 1), int32_t{0});
    const int32_t bottom = std::min(std::max(y, y + h - 1), gfx.height() - int32_t{1});
    for (int32_t row = top; row <= bottom; ++row) {
        for (int32_t col = left; col < right; ++col) {
            gfx.drawPixel(static_cast<int16_t>(col), static_cast<int16_t>(row), color);
        }
    }
}

void fillTriangle(Adafruit_GFX& gfx, int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                  int32_t x2, int32_t y2, uint16_t color) {
    gfx.fillTriangle(clampCoord(x0), clampCoord(y0), clampCoord(x1), clampCoord(y1),
                     clampCoord(x2), clampCoord(y2), color);
}

}  // namespace cdc::hal::gfx
