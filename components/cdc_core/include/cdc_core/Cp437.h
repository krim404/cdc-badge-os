/**
 * \file Cp437.h
 * \brief Canonical CP437 <-> Unicode/UTF-8 codec.
 *
 * The badge display font is CP437 (IBM-PC code page 437); all other text on
 * the system (language files, plugin strings, file contents) is UTF-8. The C
 * library and ESP-IDF have no CP437 codec, so the conversion is provided here.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace cdc::core::cp437 {

/// \brief Map a CP437 byte to its Unicode codepoint. 0x00-0x7F is ASCII.
uint32_t toUnicode(uint8_t b);

/// \brief Map a Unicode codepoint to its CP437 byte, or 0 if it has none.
uint8_t fromUnicode(uint32_t cp);

/// \brief Convert a UTF-8 string to CP437 bytes. Sequences that are not valid
/// UTF-8 per RFC 3629 (overlong forms, surrogates, codepoints above U+10FFFF)
/// and characters without a CP437 glyph are dropped; U+2026 (ellipsis) becomes "...".
std::string fromUtf8(const char* s);

/**
 * \brief Converts like \ref fromUtf8 into a buffer, without allocating.
 * \param s UTF-8 input; nullptr yields an empty string.
 * \param out Output buffer, always terminated; text that does not fit is cut
 *        before the first character that does not fit.
 * \param outSize Capacity of \p out in bytes, terminator included; 0 writes nothing.
 * \return Bytes written without the terminator.
 */
size_t fromUtf8(const char* s, char* out, size_t outSize);

/**
 * \brief Convert untrusted UTF-8 text to one line of printable CP437 display text.
 *
 * Converts like \ref fromUtf8, then drops every control byte (below 0x20 and
 * 0x7F), so the result cannot break a line or move the cursor. The result is
 * cut to fit \p outSize and always NUL-terminated.
 * \param utf8 UTF-8 input; nullptr yields an empty string.
 * \param out Output buffer; may be the input buffer itself.
 * \param outSize Capacity of \p out in bytes, terminator included; 0 writes nothing.
 */
void displaySafe(const char* utf8, char* out, size_t outSize);

/**
 * \brief Like \ref displaySafe, but text that does not fit keeps its end and
 *        starts with "..." in place of the cut beginning.
 *
 * For identifiers whose end matters most, such as domain names.
 * \param utf8 UTF-8 input; nullptr yields an empty string.
 * \param out Output buffer; may be the input buffer itself.
 * \param outSize Capacity of \p out in bytes, terminator included; 0 writes nothing.
 */
void displaySafeTail(const char* utf8, char* out, size_t outSize);

/// \brief Convert CP437 bytes to a UTF-8 string (allocated once, sized for the worst case).
std::string toUtf8(const char* s);

}  // namespace cdc::core::cp437
