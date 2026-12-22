/**
 * \file BuiltinFont.h
 * \brief Cell of the built-in Adafruit-GFX font (glcdfont), the CP437 font
 *        of the panel.
 */

#pragma once

namespace cdc::ui {

/// Advance of one character at text size 1 in pixels: 5 columns of glyph and one of spacing.
inline constexpr int BUILTIN_GLYPH_W = 6;
/// Height of one character cell at text size 1 in pixels: 7 rows of glyph and one of spacing.
inline constexpr int BUILTIN_GLYPH_H = 8;

}  // namespace cdc::ui
