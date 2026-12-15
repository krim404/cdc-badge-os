/**
 * \file
 * \brief UTF-8 text editing with a free cursor and word-wrapped lines.
 */

#include "cdc_views/TextEdit.h"

#include "cdc_core/StringUtils.h"

#include <cstring>

namespace cdc::ui::textedit {

namespace {

constexpr char NEWLINE = '\n';
constexpr char SPACE = ' ';

/**
 * \brief Start of the line after the real line starting at \p start.
 * \param width Receives the characters of the line, its newline excluded.
 */
uint16_t nextLineStart(const char* text, uint16_t len, uint16_t start, uint16_t cols,
                       uint16_t* width) {
    uint16_t pos = start;
    uint16_t n = 0;
    uint16_t afterSpace = 0;
    while (pos < len) {
        if (text[pos] == NEWLINE) {
            *width = n;
            return static_cast<uint16_t>(pos + 1);
        }
        if (n == cols) {
            if (text[pos] == SPACE) {
                *width = static_cast<uint16_t>(n + 1);
                return static_cast<uint16_t>(pos + 1);
            }
            if (afterSpace > start) {
                *width = 0;
                for (uint16_t p = start; p < afterSpace; p = nextChar(text, len, p)) ++*width;
                return afterSpace;
            }
            *width = n;
            return pos;
        }
        const uint16_t next = nextChar(text, len, pos);
        if (text[pos] == SPACE) afterSpace = next;
        pos = next;
        ++n;
    }
    *width = n;
    return len;
}

/// \brief Whether an empty line follows the last real line.
bool trailingLine(const char* text, uint16_t len, uint16_t lastWidth, uint16_t cols) {
    return len == 0 || text[len - 1] == NEWLINE || lastWidth >= cols;
}

}  // namespace

uint16_t prevChar(const char* text, uint16_t pos) {
    while (pos > 0) {
        --pos;
        if (!core::isUtf8Continuation(text[pos])) break;
    }
    return pos;
}

uint16_t nextChar(const char* text, uint16_t len, uint16_t pos) {
    if (pos >= len) return len;
    ++pos;
    while (pos < len && core::isUtf8Continuation(text[pos])) ++pos;
    return pos;
}

bool lineSpan(const char* text, uint16_t len, uint16_t cols, uint16_t line, uint16_t* start,
              uint16_t* end) {
    if (cols == 0) return false;
    uint16_t s = 0;
    uint16_t width = 0;
    for (uint16_t i = 0; s < len; ++i) {
        const uint16_t e = nextLineStart(text, len, s, cols, &width);
        if (i == line) {
            *start = s;
            *end = e;
            return true;
        }
        s = e;
        if (s >= len) {
            if (!trailingLine(text, len, width, cols) || line != i + 1) return false;
            *start = *end = len;
            return true;
        }
    }
    // Empty text: one empty line.
    if (line != 0) return false;
    *start = *end = 0;
    return true;
}

uint16_t lineCount(const char* text, uint16_t len, uint16_t cols) {
    uint16_t n = 0;
    uint16_t s = 0;
    uint16_t e = 0;
    while (lineSpan(text, len, cols, n, &s, &e)) ++n;
    return n == 0 ? 1 : n;
}

LineCol locate(const char* text, uint16_t len, uint16_t cols, uint16_t pos) {
    const uint16_t lines = lineCount(text, len, cols);
    for (uint16_t line = 0; line < lines; ++line) {
        uint16_t s = 0;
        uint16_t e = 0;
        if (!lineSpan(text, len, cols, line, &s, &e)) break;
        if (pos < e || line + 1 == lines) {
            uint16_t col = 0;
            for (uint16_t p = s; p < pos && p < len; p = nextChar(text, len, p)) ++col;
            return {line, col};
        }
    }
    return {0, 0};
}

uint16_t offsetAt(const char* text, uint16_t len, uint16_t cols, uint16_t line, uint16_t col) {
    uint16_t s = 0;
    uint16_t e = 0;
    if (!lineSpan(text, len, cols, line, &s, &e)) return len;
    const bool continues = line + 1 < lineCount(text, len, cols);
    const uint16_t last = continues && e > s ? prevChar(text, e) : e;
    uint16_t pos = s;
    for (uint16_t c = 0; c < col && pos < last; ++c) pos = nextChar(text, len, pos);
    return pos;
}

bool insert(const Buffer& buf, uint16_t* cursor, const char* utf8) {
    if (!buf.text || !buf.len || !cursor || !utf8) return false;
    const size_t n = std::strlen(utf8);
    const uint16_t len = *buf.len;
    const uint16_t at = *cursor;
    if (n == 0 || at > len || len + n > buf.maxLen) return false;
    std::memmove(buf.text + at + n, buf.text + at, len - at + 1);
    std::memcpy(buf.text + at, utf8, n);
    *buf.len = static_cast<uint16_t>(len + n);
    if (buf.fits && !buf.fits(buf.text)) {
        std::memmove(buf.text + at, buf.text + at + n, len - at + 1);
        std::memset(buf.text + len + 1, 0, n);
        *buf.len = len;
        return false;
    }
    *cursor = static_cast<uint16_t>(at + n);
    return true;
}

bool backspace(const Buffer& buf, uint16_t* cursor) {
    if (!buf.text || !buf.len || !cursor || *cursor == 0 || *cursor > *buf.len) return false;
    const uint16_t from = prevChar(buf.text, *cursor);
    const uint16_t n = static_cast<uint16_t>(*cursor - from);
    std::memmove(buf.text + from, buf.text + *cursor, *buf.len - *cursor + 1);
    std::memset(buf.text + *buf.len - n + 1, 0, n);
    *buf.len = static_cast<uint16_t>(*buf.len - n);
    *cursor = from;
    return true;
}

bool deleteForward(const Buffer& buf, uint16_t cursor) {
    if (!buf.text || !buf.len || cursor >= *buf.len) return false;
    uint16_t after = nextChar(buf.text, *buf.len, cursor);
    return backspace(buf, &after);
}

}  // namespace cdc::ui::textedit
