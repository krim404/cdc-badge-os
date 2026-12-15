#pragma once

/**
 * \file
 * \brief The count bubble of a favorite tile and a plugin list row: the count
 *        in the built-in font on a black circle (one character) or pill, with
 *        a 1 px ring in the background color around it.
 */

#include <cstddef>
#include <cstdint>
#include <cstdio>

class Adafruit_GFX;

namespace cdc::ui {

/// Largest count shown as a number; above it the bubble reads COUNT_OVERFLOW_TEXT.
inline constexpr uint16_t COUNT_SHOWN_MAX = 99;
inline constexpr char COUNT_OVERFLOW_TEXT[] = "99+";
/// Room for the longest bubble text and its NUL.
inline constexpr size_t COUNT_TEXT_LEN = sizeof(COUNT_OVERFLOW_TEXT);
/// Height of the bubble without its ring.
inline constexpr int COUNT_BUBBLE_H = 11;

/**
 * \brief Writes the bubble text of \p count: "" for 0, the number up to
 *        COUNT_SHOWN_MAX, else COUNT_OVERFLOW_TEXT.
 */
inline void formatCount(uint16_t count, char (&out)[COUNT_TEXT_LEN]) {
    if (count == 0) {
        out[0] = '\0';
    } else if (count > COUNT_SHOWN_MAX) {
        std::snprintf(out, sizeof(out), "%s", COUNT_OVERFLOW_TEXT);
    } else {
        std::snprintf(out, sizeof(out), "%u", static_cast<unsigned>(count));
    }
}

/**
 * \brief Width of the bubble of \p count without its ring; 0 for no bubble.
 */
int countBubbleWidth(uint16_t count);

/**
 * \brief Draws the bubble of \p count with its right edge at \p right and its
 *        top at \p top (ring outside). Nothing for 0.
 * \param inverted White bubble, black text and black ring, for a focused or
 *        selected background.
 */
void drawCountBubble(Adafruit_GFX* gfx, int16_t right, int16_t top, uint16_t count, bool inverted);

} // namespace cdc::ui
