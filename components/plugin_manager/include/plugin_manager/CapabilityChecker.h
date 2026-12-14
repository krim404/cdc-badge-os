/**
 * \file CapabilityChecker.h
 * \brief Load-time validation of plugin capabilities + manifest sanity.
 *
 * Performs the static checks listed in docs/capabilities.md:
 *   - plugin id rule (PluginId.h)
 *   - API-level compatibility
 *   - reserved R-Mem / ECC slots
 *   - GPIO whitelist
 *   - linear memory bounds
 *   - NVS namespace bound to the plugin id
 *   - BLE service UUIDs: 128-bit form, none reserved by the firmware
 *
 * PluginManager::checkClaims adds the checks against the other installed
 * plugins (NVS namespace, provided features).
 *
 * Runtime per-call capability checks live next to the actual host_api_*
 * implementations and use the manifest stored on the active Plugin instance.
 */

#pragma once

#include "plugin_manager/PluginManifest.h"

#include <cstdint>
#include <string>

namespace cdc::plugin_manager {

enum class CapabilityResult {
    Ok,
    ApiLevelMismatch,
    LinearMemoryOutOfRange,
    RmemNameInvalid,
    EccNameInvalid,
    GpioPinNotAllowed,
    GpioPinAlreadyHeld,
    BleServiceUuidConflict,      ///< UUID of the SIG range or a system service
    BleServiceUuidInvalid,
    NvsNamespaceConflict,        ///< namespace of another installed plugin
    NvsNamespaceInvalid,
    MissingNvsNamespace,
    FeatureNameInvalid,
    FeatureAlreadyProvided,      ///< an enabled plugin listed earlier provides it
    IdInvalid,
};

struct CapabilityCheckResult {
    CapabilityResult result;
    std::string detail;
    bool ok() const { return result == CapabilityResult::Ok; }
};

class CapabilityChecker {
public:
    [[nodiscard]] static CapabilityCheckResult validate(const PluginManifest& manifest);
};

/// True if this firmware runs a plugin built for host API level major.minor:
/// the same major and a minor up to HOST_API_LEVEL_MINOR.
[[nodiscard]] bool hostApiLevelSupported(uint32_t major, uint32_t minor);

/// True if a plugin built for host API level major.minor runs on this firmware
/// but targets a minor below HOST_API_LEVEL_MINOR. The permission page shows a
/// warning for such a plugin.
[[nodiscard]] bool hostApiLevelOlder(uint32_t major, uint32_t minor);

/// NVS namespace prefix bound to plugin `id`: `plg_` followed by the id, cut
/// to the 15-character NVS name limit. No firmware namespace starts with `plg_`.
[[nodiscard]] std::string nvsNamespacePrefix(const std::string& id);

/// NVS namespace of plugin `id`: the manifest's `nvs_namespace`, or
/// nvsNamespacePrefix(id) when the manifest names none.
[[nodiscard]] std::string nvsNamespaceFor(const std::string& id, const PluginManifest& manifest);

/// True if `ns` is a valid NVS namespace of plugin `id`: at most 15 characters
/// of `[a-z0-9_]` that start with nvsNamespacePrefix(id).
[[nodiscard]] bool nvsNamespaceBound(const std::string& id, const std::string& ns);

}  // namespace cdc::plugin_manager
