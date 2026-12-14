#pragma once

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace cdc::core {

/// Highest Unicode code point (RFC 3629).
constexpr uint32_t UNICODE_MAX = 0x10FFFF;
/// UTF-16 surrogate range, never a valid code point in UTF-8 (RFC 3629).
constexpr uint32_t SURROGATE_FIRST = 0xD800;
constexpr uint32_t SURROGATE_LAST  = 0xDFFF;

/**
 * \brief Reports whether a byte is a UTF-8 continuation byte (10xxxxxx).
 * \param c Byte to test.
 * \return `true` for continuation bytes.
 */
inline bool isUtf8Continuation(char c) {
    return (static_cast<unsigned char>(c) & 0xC0) == 0x80;
}

/**
 * \brief Decodes one UTF-8 character as specified by RFC 3629.
 * \param s Null-terminated input.
 * \param cp Receives the code point; valid only when the result is nonzero.
 * \return Byte length of the character (1 to 4), or 0 at the terminator and
 *         for a malformed, truncated, overlong, surrogate or out-of-range sequence.
 */
inline size_t decodeUtf8(const char* s, uint32_t* cp) {
    const auto* b = reinterpret_cast<const unsigned char*>(s);
    size_t len = 0;
    uint32_t min = 0;
    if (b[0] == 0) return 0;
    if (b[0] < 0x80) {
        *cp = b[0];
        return 1;
    }
    if (b[0] >= 0xC2 && b[0] <= 0xDF) {
        len = 2; min = 0x80; *cp = b[0] & 0x1F;
    } else if (b[0] >= 0xE0 && b[0] <= 0xEF) {
        len = 3; min = 0x800; *cp = b[0] & 0x0F;
    } else if (b[0] >= 0xF0 && b[0] <= 0xF4) {
        len = 4; min = 0x10000; *cp = b[0] & 0x07;
    } else {
        return 0;
    }
    for (size_t i = 1; i < len; ++i) {
        if (!isUtf8Continuation(static_cast<char>(b[i]))) return 0;
        *cp = (*cp << 6) | (b[i] & 0x3F);
    }
    if (*cp < min || *cp > UNICODE_MAX || (*cp >= SURROGATE_FIRST && *cp <= SURROGATE_LAST)) {
        return 0;
    }
    return len;
}

/**
 * \brief Reports whether a code point is safe to print on a terminal.
 * \param cp Unicode code point.
 * \return `false` for C0 controls, DEL and C1 controls, `true` otherwise.
 */
inline bool isTerminalPrintable(uint32_t cp) {
    return cp >= 0x20 && (cp < 0x7F || cp > 0x9F);
}

/**
 * \brief Copies text for a UTF-8 terminal.
 *
 * Every byte that does not start a valid UTF-8 sequence and every code point
 * that is not isTerminalPrintable() becomes `?`. The copy is cut at a
 * character boundary to fit and always terminated.
 * \param in Null-terminated input, any bytes.
 * \param out Output buffer.
 * \param outSize Size of \p out in bytes, at least 1.
 */
inline void copyTerminalSafe(const char* in, char* out, size_t outSize) {
    size_t used = 0;
    while (*in) {
        uint32_t cp = 0;
        const size_t n = decodeUtf8(in, &cp);
        const bool keep = n != 0 && isTerminalPrintable(cp);
        const size_t outLen = keep ? n : 1;
        if (used + outLen >= outSize) break;
        if (keep) {
            std::memcpy(out + used, in, n);
        } else {
            out[used] = '?';
        }
        used += outLen;
        in += n != 0 ? n : 1;
    }
    out[used] = '\0';
}

/**
 * \brief Length of the longest prefix of a UTF-8 string that fits a byte
 *        budget without ending inside a multi-byte character.
 * \param s Null-terminated UTF-8 input.
 * \param maxBytes Byte budget, terminator excluded.
 * \return Prefix length in bytes.
 */
inline size_t utf8PrefixLen(const char* s, size_t maxBytes) {
    size_t n = strnlen(s, maxBytes);
    while (n > 0 && isUtf8Continuation(s[n])) --n;
    return n;
}

/**
 * \brief Advances over leading ASCII whitespace in a C string.
 * \param s Input string pointer.
 * \return Pointer to first non-whitespace character, or `nullptr` when input is null.
 */
inline const char* skipSpaces(const char* s) {
    while (s && *s && std::isspace(static_cast<unsigned char>(*s))) {
        s++;
    }
    return s;
}

/**
 * \brief Extracts one whitespace-delimited token from a string.
 *
 * Supports `\ ` (backslash-space) as an escaped literal space inside a token,
 * so tokens may contain space characters when escaped.
 *
 * A `nullptr` cursor yields `nullptr` again, so a chain of calls needs one
 * check after its last call to detect a token that did not fit.
 *
 * \param s Input cursor position, or `nullptr` after a failed call.
 * \param out Output token buffer, always null-terminated; empty when no token
 *        is left or the token does not fit.
 * \param outSize Output buffer capacity, terminator included.
 * \return Pointer to the next unread input position (the end of the string
 *         when no token is left), or `nullptr` when \p s is `nullptr` or the
 *         token is longer than `outSize - 1` characters.
 */
inline const char* nextToken(const char* s, char* out, size_t outSize) {
    if (!out || outSize == 0) return nullptr;
    out[0] = '\0';
    s = skipSpaces(s);
    if (!s) return nullptr;
    size_t i = 0;
    while (*s && !std::isspace(static_cast<unsigned char>(*s))) {
        const bool escaped = *s == '\\' && *(s + 1) == ' ';
        if (i + 1 >= outSize) {
            out[0] = '\0';
            return nullptr;
        }
        out[i++] = escaped ? ' ' : *s;
        s += escaped ? 2 : 1;
    }
    out[i] = '\0';
    return s;
}

/**
 * \brief Replaces every `\ ` escape sequence with a single space character in-place.
 * \param s Mutable null-terminated string buffer.
 */
inline void unescapeSpaces(char* s) {
    if (!s) return;
    char* w = s;
    for (const char* r = s; *r; ) {
        if (*r == '\\' && *(r + 1) == ' ') {
            *w++ = ' ';
            r += 2;
        } else {
            *w++ = *r++;
        }
    }
    *w = '\0';
}

} // namespace cdc::core
