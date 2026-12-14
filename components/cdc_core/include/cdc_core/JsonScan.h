/**
 * \file JsonScan.h
 * \brief Non-recursive scans over JSON text read from files.
 *
 * cJSON parses nested objects and arrays recursively, one stack frame pair per
 * level. Every JSON text read from a file passes `jsonDepthWithinLimit()`
 * before it reaches `cJSON_Parse`. Neither scan validates the JSON.
 */

#pragma once

#include <cctype>
#include <cstddef>
#include <cstring>

namespace cdc::core {

/// Deepest object/array nesting accepted in JSON read from files.
inline constexpr std::size_t kMaxJsonDepth = 8;

/// A slice of JSON text; `data` is `nullptr` when nothing was found.
struct JsonSpan {
    const char* data = nullptr;
    std::size_t size = 0;
};

namespace detail {

/**
 * \param i Index of an opening quote.
 * \return Index just past the matching closing quote, or `len` when the
 *         string is unterminated.
 */
inline std::size_t skipJsonString(const char* json, std::size_t len, std::size_t i) {
    for (++i; i < len; ++i) {
        if (json[i] == '\\') {
            ++i;
        } else if (json[i] == '"') {
            return i + 1;
        }
    }
    return len;
}

inline std::size_t skipJsonSpace(const char* json, std::size_t len, std::size_t i) {
    while (i < len && std::isspace(static_cast<unsigned char>(json[i]))) ++i;
    return i;
}

}  // namespace detail

/**
 * \brief Checks that no object or array in the text nests deeper than
 *        `kMaxJsonDepth` levels.
 *
 * Brackets inside string literals do not count.
 *
 * \param json JSON text, need not be NUL-terminated.
 * \param len  Length of \p json in bytes.
 * \return true if the nesting stays within `kMaxJsonDepth`.
 */
inline bool jsonDepthWithinLimit(const char* json, std::size_t len) {
    std::size_t depth = 0;
    std::size_t i = 0;
    while (i < len) {
        const char c = json[i];
        if (c == '"') {
            i = detail::skipJsonString(json, len, i);
            continue;
        }
        if (c == '{' || c == '[') {
            if (++depth > kMaxJsonDepth) return false;
        } else if ((c == '}' || c == ']') && depth > 0) {
            --depth;
        }
        ++i;
    }
    return true;
}

/**
 * \brief Finds a string member of the top-level object without building a tree.
 *
 * Member values of any type are skipped without recursion. The key is matched
 * byte for byte against the raw key text, so a key written with escapes does
 * not match.
 *
 * \param json JSON text, need not be NUL-terminated.
 * \param len  Length of \p json in bytes.
 * \param key  Member name to look for.
 * \return The quoted string token of the first member named \p key, ready for
 *         `cJSON_ParseWithLength`; empty when the text is not an object, the
 *         member is missing, or its value is not a string.
 */
inline JsonSpan findTopLevelString(const char* json, std::size_t len, const char* key) {
    const std::size_t keyLen = std::strlen(key);
    std::size_t i = detail::skipJsonSpace(json, len, 0);
    if (i >= len || json[i] != '{') return {};
    ++i;
    for (;;) {
        i = detail::skipJsonSpace(json, len, i);
        if (i >= len || json[i] != '"') return {};
        const std::size_t keyEnd = detail::skipJsonString(json, len, i);
        const bool match = keyEnd - i == keyLen + 2 && json[keyEnd - 1] == '"' &&
                           std::memcmp(json + i + 1, key, keyLen) == 0;
        i = detail::skipJsonSpace(json, len, keyEnd);
        if (i >= len || json[i] != ':') return {};
        i = detail::skipJsonSpace(json, len, i + 1);

        if (match) {
            if (i >= len || json[i] != '"') return {};
            return {json + i, detail::skipJsonString(json, len, i) - i};
        }

        std::size_t depth = 0;
        while (i < len) {
            const char c = json[i];
            if (c == '"') {
                i = detail::skipJsonString(json, len, i);
                continue;
            }
            if (c == '{' || c == '[') {
                ++depth;
            } else if (c == '}' || c == ']') {
                if (depth == 0) break;
                --depth;
            } else if (c == ',' && depth == 0) {
                break;
            }
            ++i;
        }
        if (i >= len || json[i] != ',') return {};
        ++i;
    }
}

}  // namespace cdc::core
