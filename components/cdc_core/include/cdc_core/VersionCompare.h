/**
 * \file VersionCompare.h
 * \brief Ordering of dotted numeric versions ("N.N.N").
 */

#pragma once

#include <cstdlib>

namespace cdc::core {

/// Number of dotted numeric components compared by compareVersions().
inline constexpr int kVersionParts = 3;

/**
 * \brief Compares up to three dotted numeric version components.
 *
 * A missing or non-numeric component counts as 0.
 * \return 1 if a>b, -1 if a<b, 0 if equal across the compared components.
 */
inline int compareVersions(const char* a, const char* b) {
    for (int i = 0; i < kVersionParts; ++i) {
        char* aEnd = nullptr;
        char* bEnd = nullptr;
        const long na = std::strtol(a, &aEnd, 10);
        const long nb = std::strtol(b, &bEnd, 10);
        if (na != nb) return (na > nb) ? 1 : -1;
        a = (*aEnd == '.') ? aEnd + 1 : aEnd;
        b = (*bEnd == '.') ? bEnd + 1 : bEnd;
    }
    return 0;
}

}  // namespace cdc::core
