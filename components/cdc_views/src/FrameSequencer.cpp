/**
 * \file
 * \brief Frame drawing of FrameSet; the sequencer itself is inline in
 *        FrameSequencer.h.
 */

#include "cdc_views/FrameSequencer.h"

#include <goodisplay/gdey029T94.h>

namespace cdc::ui {

void FrameSet::drawFrame(void* gfxPtr, int16_t x, int16_t y, uint8_t frame) const {
    if (!gfxPtr || frame >= count) return;
    if (bitmaps) {
        if (!bitmaps[frame]) return;
        static_cast<Gdey029T94*>(gfxPtr)->drawBitmap(x, y, bitmaps[frame], width, height, EPD_BLACK);
    } else if (draw) {
        draw(gfxPtr, x, y, frame, ctx);
    }
}

} // namespace cdc::ui
