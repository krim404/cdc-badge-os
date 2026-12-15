/**
 * \file
 * \brief Drawing of the built-in icons; glyphs are rasterized with the
 *        built-in CP437 font at text size 2.
 */

#include "cdc_views/Icons.h"

#include <Adafruit_GFX.h>

#include <cstring>

namespace cdc::ui {

namespace {

/// A glyph at text size 2: 10x14 visible pixels, centered in the 16x16 cell.
constexpr uint8_t GLYPH_TEXT_SIZE = 2;
constexpr int16_t GLYPH_X = 3;
constexpr int16_t GLYPH_Y = 1;
constexpr uint16_t INK = 1;

} // namespace

bool iconToBitmap(IconId id, uint8_t* out) {
    if (!out) return false;
    std::memset(out, 0, ICON_BYTES);
    if (const uint8_t* bmp = iconBitmap(id)) {
        std::memcpy(out, bmp, ICON_BYTES);
        return true;
    }
    if (!iconIsGlyph(id)) return false;
    GFXcanvas1 canvas(ICON_SIZE, ICON_SIZE);
    if (!canvas.getBuffer()) return false;
    canvas.cp437(true);
    canvas.drawChar(GLYPH_X, GLYPH_Y, static_cast<unsigned char>(id), INK, INK, GLYPH_TEXT_SIZE);
    std::memcpy(out, canvas.getBuffer(), ICON_BYTES);
    return true;
}

void drawIcon(Adafruit_GFX* gfx, int16_t x, int16_t y, IconId id, uint16_t color) {
    if (!gfx) return;
    uint8_t bmp[ICON_BYTES];
    if (!iconToBitmap(id, bmp)) return;
    gfx->drawBitmap(x, y, bmp, ICON_SIZE, ICON_SIZE, color);
}

} // namespace cdc::ui
