/**
 * \file PluginId.h
 * \brief The one rule for plugin ids.
 *
 * An id is 2 to PLUGIN_ID_MAX_LEN characters of `[a-z0-9_]`, starting with a
 * letter. Ids name files on the FAT volume (which folds case), NVS namespaces
 * and the owner of secure-element slots, so every path that takes an id from
 * outside (shell, directory listing, manifest) checks it with isValidPluginId().
 */

#pragma once

#include <cstddef>

namespace cdc::plugin_manager {

inline constexpr size_t PLUGIN_ID_MIN_LEN = 2;
inline constexpr size_t PLUGIN_ID_MAX_LEN = 32;

[[nodiscard]] inline bool isValidPluginId(const char* id, size_t len)
{
    if (!id || len < PLUGIN_ID_MIN_LEN || len > PLUGIN_ID_MAX_LEN) return false;
    if (id[0] < 'a' || id[0] > 'z') return false;
    for (size_t i = 1; i < len; ++i) {
        const char c = id[i];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
        if (!ok) return false;
    }
    return true;
}

[[nodiscard]] inline bool isValidPluginId(const char* id)
{
    if (!id) return false;
    size_t len = 0;
    while (len <= PLUGIN_ID_MAX_LEN && id[len] != '\0') ++len;
    return isValidPluginId(id, len);
}

}  // namespace cdc::plugin_manager
