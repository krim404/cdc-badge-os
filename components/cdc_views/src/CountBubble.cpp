/**
 * \file
 * \brief Drawing of the count bubble.
 */

#include "cdc_views/CountBubble.h"
#include "cdc_ui/BuiltinFont.h"

#include <Adafruit_GFX.h>
#include <goodisplay/gdey029T94.h>

#include <cstring>

namespace cdc::ui {

namespace {

constexpr int TEXT_PAD_X = 3;
constexpr int TEXT_TOP = 2;
constexpr int RING = 1;

} // namespace

int countBubbleWidth(uint16_t count) {
    char text[COUNT_TEXT_LEN];
    formatCount(count, text);
    const int n = static_cast<int>(std::strlen(text));
    if (n == 0) return 0;
    if (n == 1) return COUNT_BUBBLE_H;
    return n * BUILTIN_GLYPH_W - 1 + 2 * TEXT_PAD_X;
}

void drawCountBubble(Adafruit_GFX* gfx, int16_t right, int16_t top, uint16_t count, bool inverted) {
    if (!gfx) return;
    char text[COUNT_TEXT_LEN];
    formatCount(count, text);
    const int w = countBubbleWidth(count);
    if (w == 0) return;
    const uint16_t fill = inverted ? EPD_WHITE : EPD_BLACK;
    const uint16_t ink = inverted ? EPD_BLACK : EPD_WHITE;
    const int x = right - w + 1;
    const int radius = COUNT_BUBBLE_H / 2;
    gfx->fillRoundRect(x - RING, top - RING, w + 2 * RING, COUNT_BUBBLE_H + 2 * RING, radius + RING, ink);
    gfx->fillRoundRect(x, top, w, COUNT_BUBBLE_H, radius, fill);
    const int textW = static_cast<int>(std::strlen(text)) * BUILTIN_GLYPH_W - 1;
    gfx->setFont(nullptr);
    gfx->setTextSize(1);
    gfx->setTextColor(ink);
    gfx->setCursor(x + (w - textW) / 2, top + TEXT_TOP);
    for (const char* p = text; *p; ++p) gfx->write(static_cast<uint8_t>(*p));
}

} // namespace cdc::ui
