#pragma once

#include <cstdint>

namespace cdc::ui::textedit {

/**
 * \brief Editing and layout of a UTF-8 text with a free cursor, for the
 *        keyboard editor of T9InputView.
 *
 * Offsets count bytes and always sit on a character start. A visual line
 * holds at most `cols` characters; a line that overflows breaks after its
 * last space, or inside a word longer than a line. A newline ends its line
 * and belongs to it; a space at the break hangs at the end of its line. After
 * a text that is empty, ends with a newline or fills its last line comes one
 * more, empty line for the cursor at the end.
 */

/// A position as line and column (characters from the line start).
struct LineCol {
    uint16_t line;
    uint16_t col;
};

/// \return Offset of the character before \p pos, 0 at the start.
uint16_t prevChar(const char* text, uint16_t pos);

/// \return Offset after the character at \p pos, \p len at the end.
uint16_t nextChar(const char* text, uint16_t len, uint16_t pos);

/// \return Number of visual lines, at least 1.
uint16_t lineCount(const char* text, uint16_t len, uint16_t cols);

/**
 * \brief Byte range of a visual line.
 * \param start Receives the offset of its first character.
 * \param end Receives the start of the next line, or \p len for the last.
 * \return false if the text has fewer lines.
 */
bool lineSpan(const char* text, uint16_t len, uint16_t cols, uint16_t line, uint16_t* start,
              uint16_t* end);

/// \return Line and column of an offset.
LineCol locate(const char* text, uint16_t len, uint16_t cols, uint16_t pos);

/**
 * \return Offset at a line and column, the column clamped to the line: a
 *         line that continues on the next ends before its last character
 *         (its newline or hanging space or the next line's start).
 */
uint16_t offsetAt(const char* text, uint16_t len, uint16_t cols, uint16_t line, uint16_t col);

/**
 * \brief A text buffer of a caller with its byte limit and acceptance check.
 */
struct Buffer {
    char* text;                     ///< NUL-terminated, at least maxLen + 1 bytes
    uint16_t* len;                  ///< Length in bytes
    uint16_t maxLen;                ///< Byte limit
    bool (*fits)(const char* text); ///< Check every inserted text must pass, or nullptr
};

/**
 * \brief Inserts UTF-8 text at the cursor and moves the cursor behind it.
 * \return false, with nothing changed, if it would exceed maxLen or fails fits.
 */
bool insert(const Buffer& buf, uint16_t* cursor, const char* utf8);

/// \brief Deletes the character before the cursor. \return false at the start.
bool backspace(const Buffer& buf, uint16_t* cursor);

/// \brief Deletes the character at the cursor. \return false at the end.
bool deleteForward(const Buffer& buf, uint16_t cursor);

}  // namespace cdc::ui::textedit
