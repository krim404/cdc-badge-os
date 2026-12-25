/**
 * \file PluginInstall.h
 * \brief Install steps shared by the plugin install routes (serial upload,
 *        plugin shop): a file is written to a staged path next to its target,
 *        a staged manifest is checked, then the staged file replaces the
 *        installed one. Main task only.
 */

#pragma once

#include "plugin_manager/PluginManifest.h"

#include <cstdint>
#include <string>

namespace cdc::plugin_manager {

/// Files of an installed plugin.
enum class PluginFileKind : uint8_t { Wasm, Aot, Meta, Lang };

/// Suffix of the staged file next to its target.
inline constexpr const char* kStagedSuffix = ".partial";

/// \return Path of the installed file of \p kind of plugin \p id.
std::string pluginFilePath(const std::string& id, PluginFileKind kind);

/// \return Staged path of \p target: `<target>.partial`.
std::string stagedPath(const std::string& target);

/// \return true if the plugins partition has at least \p bytes free.
bool hasRoomFor(uint64_t bytes);

/// Outcome of checkStagedManifest().
enum class ManifestCheck : uint8_t {
    Ok,
    Invalid,   ///< Unreadable, unparsable or naming another plugin.
    Rejected,  ///< Refused by CapabilityChecker::validate().
    ApiLevel,  ///< Refused by CapabilityChecker::validate(): the host API level is not supported.
};

/**
 * \brief Checks a staged manifest of plugin \p id like the install does:
 *        PluginManager::readManifest(), then CapabilityChecker::validate().
 * \param manifest Receives the parsed manifest.
 * \param detail Receives the rejection detail for ManifestCheck::Rejected and ApiLevel.
 */
ManifestCheck checkStagedManifest(const std::string& path, const std::string& id,
                                  PluginManifest& manifest, std::string& detail);

/**
 * \brief Moves a completely written staged file over the installed file of
 *        \p kind. For a binary it first unloads the plugin if it is the
 *        foreground plugin and removes the other binary form; afterwards it
 *        reloads a background plugin. After a language file the loaded plugins
 *        read their translations again; the firmware translations and the open
 *        views stay.
 * \return false if the staged file could not replace the target.
 */
bool commitPluginFile(const std::string& id, PluginFileKind kind, const std::string& staged);

}  // namespace cdc::plugin_manager
