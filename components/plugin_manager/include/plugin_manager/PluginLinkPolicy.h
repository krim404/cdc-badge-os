/**
 * \file PluginLinkPolicy.h
 * \brief File names of a plugin's own folder and the links a plugin's
 *        Markdown view may activate.
 *
 * Header-only and free of ESP-IDF dependencies so the host tests use the
 * real policy.
 */
#pragma once

#include <cstddef>
#include <cstring>

namespace cdc::plugin_manager {

/// Longest file name in a plugin's folder, in bytes.
inline constexpr size_t SANDBOX_NAME_MAX = 64;

/// \return true if \p name is a bare file name of the plugin's own folder:
///         [A-Za-z0-9._-], no path separator, no leading dot, at most
///         SANDBOX_NAME_MAX bytes.
inline bool isSandboxName(const char* name)
{
    if (!name || !*name || name[0] == '.') return false;
    const size_t n = std::strlen(name);
    if (n > SANDBOX_NAME_MAX) return false;
    for (size_t i = 0; i < n; ++i) {
        const char c = name[i];
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

/**
 * \brief Whether a link in Markdown shown by a plugin can be activated.
 *
 * A URL link (`[text](url)`) needs the `http` capability. A local image link
 * (`![text](file)`) needs `vfat` and names a file of the plugin's own folder
 * (\ref isSandboxName). Any other link is shown as plain text.
 * \param image true for a local image link, false for a URL link.
 * \param target Link target as written in the Markdown.
 * \param http The plugin holds the `http` capability.
 * \param vfat The plugin holds the `vfat` capability.
 */
inline bool pluginLinkActive(bool image, const char* target, bool http, bool vfat)
{
    return image ? vfat && isSandboxName(target) : http;
}

}  // namespace cdc::plugin_manager
