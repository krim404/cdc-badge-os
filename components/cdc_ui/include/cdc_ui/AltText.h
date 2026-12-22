/**
 * \file AltText.h
 * \brief What speech output says for a glyph or a text marker that shows a
 *        state: the list icons with a meaning and the state markers drawn in
 *        labels ("[x]", "[ON]"). A glyph or text without an entry only
 *        decorates or reads as it is.
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace cdc::ui {

/// CP437 glyphs with a meaning as a list icon (host API UI_ICON_ERROR,
/// UI_ICON_HEART, UI_ICON_ALERT), the '*' that marks an entry that is on,
/// connected or chosen, and the check mark of something installed.
inline constexpr uint8_t GLYPH_ERROR = 0x01;
inline constexpr uint8_t GLYPH_FAVORITE = 0x03;
inline constexpr uint8_t GLYPH_WARNING = 0x13;
inline constexpr uint8_t GLYPH_ACTIVE = '*';
inline constexpr uint8_t GLYPH_INSTALLED = 0xFB;

/**
 * \brief Speech output text of list icon glyph \p glyph in the UI language,
 *        CP437.
 * \return nullptr for a glyph that only decorates.
 */
const char* glyphAlt(uint8_t glyph);

/**
 * \brief Speech output text of the state marker that starts \p text, in the
 *        UI language, CP437: "[x]" reads checked, "[ON]" on.
 * \param text CP437, not necessarily terminated.
 * \param len Bytes of \p text.
 * \param markerLen Bytes of the marker on a match.
 * \return nullptr when \p text starts with no marker.
 */
const char* markerAlt(const char* text, size_t len, size_t* markerLen);

}  // namespace cdc::ui
