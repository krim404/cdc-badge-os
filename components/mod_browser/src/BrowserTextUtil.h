#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

/**
 * \file BrowserTextUtil.h
 * \brief Tiny text helpers shared by the browser's pure-logic units.
 *
 * Inline + header-guarded so the tokenizer, extractor, URL resolver and feed
 * parser can all use them without duplicate-symbol clashes when host tests
 * include several translation units together. Host-safe (no locale, no ESP/GFX).
 */

namespace cdc::browser::util {

inline char lc(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c; }

inline bool isWs(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

/// \brief C0 control byte or DEL.
inline bool isControl(char c)
{
    const auto b = static_cast<unsigned char>(c);
    return b < 0x20 || b == 0x7F;
}

inline bool isNameChar(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '-' || c == ':' || c == '_';
}

/// \brief Case-insensitive compare of \p aLen chars of \p a against NUL-terminated \p b.
inline bool ieq(const char* a, size_t aLen, const char* b)
{
    for (size_t i = 0; i < aLen; ++i) {
        if (!b[i] || lc(a[i]) != lc(b[i])) return false;
    }
    return b[aLen] == '\0';
}

/// \brief Case-insensitive prefix test of NUL-terminated \p s against \p prefix.
inline bool istartsWith(const char* s, const char* prefix)
{
    for (; *prefix; ++s, ++prefix) {
        if (!*s || lc(*s) != lc(*prefix)) return false;
    }
    return true;
}

constexpr size_t kCharsetCap = 32;  ///< Longest charset label kept.
constexpr char kCdataOpen[] = "![CDATA[";  ///< Tag text that opens a CDATA section (after '<').
constexpr size_t kCdataOpenLen = sizeof(kCdataOpen) - 1;

constexpr uint32_t kMaxCodepoint = 0x10FFFF;
constexpr uint32_t kInvalidCp = 0xFFFFFFFFu;  ///< utf8Decode() result for an invalid sequence.
constexpr size_t kMaxUtf8Len = 4;              ///< Longest UTF-8 encoding of one scalar value.

/// \brief True for a Unicode scalar value (no surrogate, at most U+10FFFF).
inline bool isScalar(uint32_t cp) { return cp <= kMaxCodepoint && (cp < 0xD800 || cp > 0xDFFF); }

/// \brief Encode scalar value \p cp as UTF-8 into \p out (room for kMaxUtf8Len bytes).
/// \return Number of bytes written.
inline size_t utf8Encode(uint32_t cp, char* out)
{
    if (cp < 0x80) {
        out[0] = static_cast<char>(cp);
        return 1;
    }
    if (cp < 0x800) {
        out[0] = static_cast<char>(0xC0 | (cp >> 6));
        out[1] = static_cast<char>(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = static_cast<char>(0xE0 | (cp >> 12));
        out[1] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out[2] = static_cast<char>(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = static_cast<char>(0xF0 | (cp >> 18));
    out[1] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
    out[2] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out[3] = static_cast<char>(0x80 | (cp & 0x3F));
    return 4;
}

/**
 * \brief Decode the UTF-8 sequence at \p p (RFC 3629) and advance \p p past it.
 * \return The scalar value, or kInvalidCp for an invalid, overlong or truncated
 *         sequence (then exactly one byte is consumed). \p p must not point at NUL.
 */
inline uint32_t utf8Decode(const unsigned char*& p)
{
    static constexpr uint32_t kMin[4] = {0x0, 0x80, 0x800, 0x10000};
    const unsigned char c = *p;
    uint32_t cp;
    uint8_t cont;
    if (c < 0x80) { ++p; return c; }
    if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; cont = 1; }
    else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; cont = 2; }
    else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; cont = 3; }
    else { ++p; return kInvalidCp; }
    for (uint8_t i = 1; i <= cont; ++i) {
        if ((p[i] & 0xC0) != 0x80) { ++p; return kInvalidCp; }
        cp = (cp << 6) | (p[i] & 0x3F);
    }
    if (cp < kMin[cont] || !isScalar(cp)) { ++p; return kInvalidCp; }
    p += cont + 1;
    return cp;
}

constexpr size_t kMaxCharRefLen = 10;  ///< Longest reference body accepted ("#x10FFFF" plus slack).

/**
 * \brief Decode the body of a character reference (the text between '&' and ';'):
 *        one of the five XML names (amp, lt, gt, quot, apos) or a decimal or
 *        hexadecimal numeric reference to a scalar value other than U+0000.
 * \return true and set \p cp when \p body is such a reference.
 */
inline bool decodeCharRef(const char* body, size_t len, uint32_t& cp)
{
    struct Named { const char* name; char ch; };
    static constexpr Named kNamed[] = {{"amp", '&'}, {"lt", '<'}, {"gt", '>'},
                                       {"quot", '"'}, {"apos", '\''}};
    if (len == 0 || len > kMaxCharRefLen) return false;
    if (body[0] != '#') {
        for (const Named& n : kNamed) {
            if (std::strlen(n.name) == len && std::memcmp(body, n.name, len) == 0) {
                cp = static_cast<unsigned char>(n.ch);
                return true;
            }
        }
        return false;
    }
    const bool hex = len > 1 && (body[1] == 'x' || body[1] == 'X');
    size_t i = hex ? 2 : 1;
    if (i >= len) return false;
    uint32_t v = 0;
    for (; i < len; ++i) {
        const char c = body[i];
        uint32_t d;
        if (c >= '0' && c <= '9') d = static_cast<uint32_t>(c - '0');
        else if (hex && c >= 'a' && c <= 'f') d = static_cast<uint32_t>(c - 'a' + 10);
        else if (hex && c >= 'A' && c <= 'F') d = static_cast<uint32_t>(c - 'A' + 10);
        else return false;
        v = v * (hex ? 16u : 10u) + d;
        if (v > kMaxCodepoint) return false;
    }
    if (v == 0 || !isScalar(v)) return false;
    cp = v;
    return true;
}

/// \brief Decode the references accepted by decodeCharRef() in place (the text only shrinks).
inline void decodeCharRefs(char* s)
{
    if (!s) return;
    char* w = s;
    for (const char* r = s; *r;) {
        if (*r == '&') {
            const char* semi = r + 1;
            while (*semi && *semi != ';' && static_cast<size_t>(semi - r) <= kMaxCharRefLen) ++semi;
            uint32_t cp;
            if (*semi == ';' && decodeCharRef(r + 1, static_cast<size_t>(semi - r - 1), cp)) {
                w += utf8Encode(cp, w);
                r = semi + 1;
                continue;
            }
        }
        *w++ = *r++;
    }
    *w = '\0';
}

/**
 * \brief Copy the value of the `charset` parameter of a Content-Type value (or a
 *        meta `content` attribute) into \p out, without quotes.
 * \return true if a non-empty value was found and fits.
 */
inline bool charsetParam(const char* contentType, char* out, size_t cap)
{
    if (!contentType || !out || cap == 0) return false;
    out[0] = '\0';
    for (const char* p = contentType; *p; ++p) {
        if (!istartsWith(p, "charset=")) continue;
        p += 8;
        if (*p == '"' || *p == '\'') ++p;
        size_t n = 0;
        while (p[n] && p[n] != ';' && p[n] != '"' && p[n] != '\'' && !isWs(p[n])) ++n;
        if (n == 0 || n >= cap) return false;
        std::memcpy(out, p, n);
        out[n] = '\0';
        return true;
    }
    return false;
}

/// \brief True if \p name (length \p len) labels ISO-8859-1 or its windows-1252 superset.
inline bool isLatin1Charset(const char* name, size_t len)
{
    static constexpr const char* kLabels[] = {"iso-8859-1", "iso8859-1", "iso_8859-1", "latin1",
                                              "l1",         "windows-1252", "cp1252"};
    for (const char* l : kLabels) {
        if (ieq(name, len, l)) return true;
    }
    return false;
}

}  // namespace cdc::browser::util
