/**
 * \file HostApiLevel.h
 * \brief The host API level a plugin needs, as the manifest
 *        (`host_api_level_min`) and the shop catalog give it.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace cdc::plugin_manager {

/// Host API level MAJOR.MINOR.PATCH.
struct HostApiLevel {
    uint16_t major = 0;
    uint16_t minor = 0;
    uint16_t patch = 0;  ///< 0 for a `MAJOR.MINOR` level.
};

namespace detail {

/// Most decimal digits of one level part.
inline constexpr std::ptrdiff_t kApiLevelPartDigits = 5;
inline constexpr uint32_t kDecimalBase = 10;

/// Reads one part of [begin, end): 1 to kApiLevelPartDigits decimal digits, at most UINT16_MAX.
[[nodiscard]] inline bool parseApiLevelPart(const char* begin, const char* end, uint16_t& out)
{
    if (begin == end || end - begin > kApiLevelPartDigits) return false;
    uint32_t v = 0;
    for (const char* p = begin; p != end; ++p) {
        if (*p < '0' || *p > '9') return false;
        v = v * kDecimalBase + static_cast<uint32_t>(*p - '0');
    }
    if (v > UINT16_MAX) return false;
    out = static_cast<uint16_t>(v);
    return true;
}

}  // namespace detail

/**
 * \brief Reads "MAJOR.MINOR" or "MAJOR.MINOR.PATCH" with 16-bit decimal parts;
 *        a missing PATCH is 0.
 * \param text NUL-terminated level, nullptr refused.
 * \param out Receives the level; written in part also on failure.
 * \return false for any other text.
 */
[[nodiscard]] inline bool parseHostApiLevel(const char* text, HostApiLevel& out)
{
    if (!text) return false;
    const char* end = text + std::strlen(text);
    const char* dot = std::strchr(text, '.');
    if (!dot || !detail::parseApiLevelPart(text, dot, out.major)) return false;
    const char* dot2 = std::strchr(dot + 1, '.');
    out.patch = 0;
    if (!dot2) return detail::parseApiLevelPart(dot + 1, end, out.minor);
    return detail::parseApiLevelPart(dot + 1, dot2, out.minor) && detail::parseApiLevelPart(dot2 + 1, end, out.patch);
}

}  // namespace cdc::plugin_manager
