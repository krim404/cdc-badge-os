/**
 * \file LanguageCode.h
 * \brief Format of the language codes used in file names and NVS, and the
 *        size limit of a language file.
 */

#pragma once

#include <cstddef>

namespace cdc::ui {

/// Shortest accepted language code in characters.
inline constexpr std::size_t kMinLanguageCodeLen = 2;
/// Longest accepted language code in characters.
inline constexpr std::size_t kMaxLanguageCodeLen = 8;
/// Largest language file the firmware reads, in bytes.
inline constexpr long kMaxLanguageFileBytes = 1024 * 1024;

/**
 * \brief Checks a language code against `[a-z]{2,8}`.
 * \param code NUL-terminated code, may be `nullptr`.
 * \return true if \p code is 2 to 8 lower-case ASCII letters.
 */
inline bool isValidLanguageCode(const char* code) {
    if (!code) return false;
    std::size_t n = 0;
    for (; code[n] != '\0'; ++n) {
        if (n == kMaxLanguageCodeLen || code[n] < 'a' || code[n] > 'z') return false;
    }
    return n >= kMinLanguageCodeLen;
}

}  // namespace cdc::ui
