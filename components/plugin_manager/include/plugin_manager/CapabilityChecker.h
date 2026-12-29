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
 *   - number and length of the message types
 *   - capability and pins of the UART and the GPIO trigger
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
    MessageTypeInvalid,          ///< too many message_types or one of invalid length
    UartTriggerInvalid,          ///< uart_trigger without `uart` or without a granted pin
    GpioTriggerInvalid,          ///< gpio_trigger without a granted pin or on the pin of uart_trigger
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

/// True if the manifest grants GPIO `pin`: listed in `gpio_pins`, `pwm_pins`
/// or `adc_pins`, or a Grove/SAO pin with `grove`/`sao`.
[[nodiscard]] bool manifestGrantsPin(const PluginCapabilities& cap, uint8_t pin);

/// True if this firmware runs a plugin built for host API level \p level:
/// the same major and (minor, patch) up to
/// (HOST_API_LEVEL_MINOR, HOST_API_LEVEL_PATCH), compared in that order.
[[nodiscard]] bool hostApiLevelSupported(const HostApiLevel& level);

/// True if a plugin built for host API level \p level runs on this
/// firmware but targets a lower (minor, patch). The permission page shows a
/// warning for such a plugin.
[[nodiscard]] bool hostApiLevelOlder(const HostApiLevel& level);

/// "major.minor.patch" of a host API level, for messages.
[[nodiscard]] std::string hostApiLevelText(const HostApiLevel& level);

/// "plugin needs host API <level>, firmware provides <HOST_API_LEVEL_STR>", for logs and the shell.
[[nodiscard]] std::string hostApiLevelMismatchText(const HostApiLevel& level);

/// NVS namespace prefix bound to plugin `id`: `plg_` followed by the id, cut
/// to the 15-character NVS name limit. No firmware namespace starts with `plg_`.
[[nodiscard]] std::string nvsNamespacePrefix(const std::string& id);

/// NVS namespace of plugin `id`: the manifest's `nvs_namespace`, or
/// nvsNamespacePrefix(id) when the manifest names none or one that is not
/// bound to `id`.
[[nodiscard]] std::string nvsNamespaceFor(const std::string& id, const PluginManifest& manifest);

/// True if installed plugin `other_id` with namespace `other_ns` keeps plugin
/// `id` from using namespace `ns`: both have the same one. The plugin whose
/// default namespace it is (nvsNamespacePrefix) wins over one that only
/// declares it.
[[nodiscard]] bool nvsNamespaceConflict(const std::string& id, const std::string& ns,
                                        const std::string& other_id, const std::string& other_ns);

/// True if `ns` is a valid NVS namespace of plugin `id`: at most 15 characters
/// of `[a-z0-9_]` that start with nvsNamespacePrefix(id).
[[nodiscard]] bool nvsNamespaceBound(const std::string& id, const std::string& ns);

}  // namespace cdc::plugin_manager
