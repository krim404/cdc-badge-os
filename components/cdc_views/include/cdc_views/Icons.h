#pragma once

/**
 * \file
 * \brief Built-in icons: the glyphs of the CP437 font and 16x16 bitmaps.
 *
 * One id space names every built-in icon; the ids and names are a stable
 * public contract (manifest field `icon`, host API, stored favorites):
 *  - 0x001 to 0x0FF: the CP437 glyph with that code, named "glyph:XX" (two
 *    upper case hex digits). The empty glyphs 0x00, 0x20 and 0xFF are no icon.
 *  - ICON_BITMAP_BASE (0x100) and up: the 16x16 bitmaps of IconArt.inc in
 *    their order there, named by their name ("sun"). New icons are appended.
 *  - 0 (IconId::NONE) is no icon.
 *
 * A glyph shows at text size 2, its 10x14 visible pixels centered in the
 * 16x16 cell. An icon bitmap is ICON_BYTES bytes: ICON_SIZE rows top to
 * bottom, two bytes per row, the most significant bit of the first byte is the
 * leftmost pixel and a set bit is black. This is the layout of
 * Adafruit_GFX::drawBitmap() and of the manifest field `icon_bitmap`
 * (ICON_HEX_LEN hex digits).
 */

#include "cdc_ui/AltText.h"

#include <cstddef>
#include <cstdint>

class Adafruit_GFX;

namespace cdc::ui {

/// Width and height of an icon in pixels.
inline constexpr int ICON_SIZE = 16;
/// Bytes of one icon bitmap.
inline constexpr size_t ICON_BYTES = ICON_SIZE * ICON_SIZE / 8;
/// Hex digits of one icon bitmap in a manifest.
inline constexpr size_t ICON_HEX_LEN = ICON_BYTES * 2;
/// Id of the first bitmap icon; the ids below it are CP437 glyphs.
inline constexpr uint16_t ICON_BITMAP_BASE = 0x100;
/// Longest icon name ("glyph:XX", "bluetooth") with its NUL.
inline constexpr size_t ICON_NAME_LEN = 16;

/** \brief A built-in icon: a glyph code, a bitmap icon or NONE. */
enum class IconId : uint16_t {
    NONE = 0,
    BITMAP_BEFORE_FIRST = ICON_BITMAP_BASE - 1,
#define ICON_ART(id, name, ...) id,
#include "cdc_views/IconArt.inc"
#undef ICON_ART
    BITMAP_END
};

/// Number of bitmap icons.
inline constexpr uint16_t ICON_BITMAP_COUNT =
    static_cast<uint16_t>(IconId::BITMAP_END) - ICON_BITMAP_BASE;

/** \brief Icon of the CP437 glyph \p code. */
constexpr IconId glyphIcon(uint8_t code) { return static_cast<IconId>(code); }

/** \brief Whether \p id is a glyph that shows something (not 0x00, 0x20, 0xFF). */
bool iconIsGlyph(IconId id);

/** \brief Whether \p id is a glyph or a bitmap icon; false for NONE and unknown ids. */
bool iconValid(IconId id);

/** \brief Bitmap of the bitmap icon \p id; nullptr for a glyph, NONE or an unknown id. */
const uint8_t* iconBitmap(IconId id);

/**
 * \brief Writes the name of \p id ("sun", "glyph:03").
 * \return false for an invalid id; \p out is then "".
 */
bool iconName(IconId id, char* out, size_t outSize);

/**
 * \brief Speech output text of icon \p id in the UI language, CP437: glyphAlt()
 *        of a glyph.
 * \return nullptr for an icon that only decorates, every bitmap icon included.
 */
const char* iconAlt(IconId id);

/** \brief Icon named \p name; NONE for nullptr, an unknown name or an empty glyph. */
IconId iconByName(const char* name);

/** \brief Number of icons in the picker: the bitmap icons, then the glyphs. */
uint16_t iconPickerCount();

/** \brief Icon at \p index of the picker order; NONE past the end. */
IconId iconPickerAt(uint16_t index);

/** \brief Picker index of \p id; 0 for an invalid id. */
uint16_t iconPickerIndex(IconId id);

/**
 * \brief Parses an `icon_bitmap` value.
 * \param hex Hex digits, upper or lower case, not NUL-terminated.
 * \param len Length of \p hex; anything but ICON_HEX_LEN is refused.
 * \param out ICON_BYTES bytes, written only on success.
 * \return Whether \p hex is a valid icon bitmap.
 */
bool parseIconBitmap(const char* hex, size_t len, uint8_t* out);

/**
 * \brief Writes the 16x16 bitmap of \p id; a glyph is drawn at text size 2,
 *        centered.
 * \param out ICON_BYTES bytes.
 * \return false for an invalid id; \p out is then cleared.
 */
bool iconToBitmap(IconId id, uint8_t* out);

/**
 * \brief Draws icon \p id with its top left corner at \p x, \p y in \p color;
 *        the other pixels of the cell stay as they are.
 */
void drawIcon(Adafruit_GFX* gfx, int16_t x, int16_t y, IconId id, uint16_t color);

} // namespace cdc::ui
