#include "plugin_manager/CapabilityChecker.h"
#include "cdc_core/VersionCompare.h"
#include "BleReservedUuid.h"
#include "plugin_manager/ExtFeatureName.h"
#include "plugin_manager/PluginGpioPolicy.h"
#include "plugin_manager/PluginId.h"
#include "plugin_manager/host_api.h"

#include <cctype>

namespace cdc::plugin_manager {

namespace {

// ESP-IDF NVS namespace identifier is bounded to 15 chars + NUL.
constexpr size_t NVS_NAMESPACE_MAX_LEN = 15;

// Every plugin NVS namespace starts with this, followed by the plugin id.
constexpr char NVS_PLUGIN_PREFIX[] = "plg_";

// rmem slot name fits the on-chip 16-byte name field minus trailing NUL.
constexpr size_t RMEM_NAME_MAX_LEN = HOST_RMEM_NAME_MAX;

// Most message types one manifest declares.
constexpr size_t MESSAGE_TYPES_MAX = 16;

// Plugin linear memory and runtime structures live in PSRAM (Fast Interpreter).
// This range-checks the manifest's linear_memory_kb, which Plugin::load applies
// as the linear memory cap; the operand+frame stack is a fixed 64 KB allocated
// in Plugin.cpp.
constexpr uint32_t LINEAR_MEMORY_MIN_KB = 16;
constexpr uint32_t LINEAR_MEMORY_MAX_KB = 4096;

// 8-4-4-4-12 lowercase hex with dashes, e.g. "0000180a-0000-1000-8000-00805f9b34fb".
bool isValidUuid128(const std::string& s)
{
    static constexpr size_t kLen = 36;
    static constexpr size_t kDashPos[] = {8, 13, 18, 23};
    if (s.size() != kLen) return false;
    for (size_t pos : kDashPos) if (s[pos] != '-') return false;
    for (size_t i = 0; i < kLen; ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) continue;
        char c = s[i];
        bool digit = (c >= '0' && c <= '9');
        bool lower = (c >= 'a' && c <= 'f');
        if (!digit && !lower) return false;
    }
    return true;
}

}  // namespace

CapabilityCheckResult CapabilityChecker::validate(const PluginManifest& m)
{
    if (!isValidPluginId(m.id.c_str(), m.id.size())) {
        return { CapabilityResult::IdInvalid,
                 "id must be [a-z][a-z0-9_], " + std::to_string(PLUGIN_ID_MIN_LEN) + "-" +
                     std::to_string(PLUGIN_ID_MAX_LEN) + " chars" };
    }

    if (!hostApiLevelSupported(m.api_level)) {
        return { CapabilityResult::ApiLevelMismatch, hostApiLevelMismatchText(m.api_level) };
    }

    if (m.linear_memory_kb < LINEAR_MEMORY_MIN_KB ||
        m.linear_memory_kb > LINEAR_MEMORY_MAX_KB) {
        return { CapabilityResult::LinearMemoryOutOfRange,
                 "linear_memory_kb out of [" +
                     std::to_string(LINEAR_MEMORY_MIN_KB) + ", " +
                     std::to_string(LINEAR_MEMORY_MAX_KB) + "]" };
    }

    for (const std::string& name : m.capabilities.rmem) {
        if (name.empty() || name.size() > RMEM_NAME_MAX_LEN) {
            return { CapabilityResult::RmemNameInvalid,
                     "rmem name '" + name + "' must be 1-" +
                         std::to_string(RMEM_NAME_MAX_LEN) + " chars" };
        }
    }

    for (const std::string& name : m.capabilities.ecc) {
        if (name.empty() || name.size() > HOST_ECC_NAME_MAX) {
            return { CapabilityResult::EccNameInvalid,
                     "ecc name '" + name + "' must be 1-" +
                         std::to_string(HOST_ECC_NAME_MAX) + " chars" };
        }
    }

    for (uint8_t pin : m.capabilities.gpio_pins) {
        if (gpio_policy::isBlocked(pin)) {
            return { CapabilityResult::GpioPinNotAllowed,
                     "GPIO " + std::to_string(pin) + " is reserved by firmware hardware" };
        }
        if (!gpio_policy::isAllowed(pin)) {
            return { CapabilityResult::GpioPinNotAllowed,
                     "GPIO " + std::to_string(pin) + " not on plugin whitelist" };
        }
    }

    for (uint8_t pin : m.capabilities.pwm_pins) {
        if (gpio_policy::isBlocked(pin)) {
            return { CapabilityResult::GpioPinNotAllowed,
                     "PWM pin " + std::to_string(pin) + " is reserved by firmware hardware" };
        }
        if (!gpio_policy::isAllowed(pin)) {
            return { CapabilityResult::GpioPinNotAllowed,
                     "PWM pin " + std::to_string(pin) + " not on plugin whitelist" };
        }
    }

    for (uint8_t pin : m.capabilities.adc_pins) {
        if (gpio_policy::isBlocked(pin)) {
            return { CapabilityResult::GpioPinNotAllowed,
                     "ADC pin " + std::to_string(pin) + " is reserved by firmware hardware" };
        }
        if (!gpio_policy::isAllowed(pin)) {
            return { CapabilityResult::GpioPinNotAllowed,
                     "ADC pin " + std::to_string(pin) + " not on plugin whitelist" };
        }
    }

    for (uint8_t bus : m.capabilities.i2c_bus) {
        // Bus 0 is the internal charger + IO expander bus. Plugins must never
        // touch it - that bus controls power and IO expansion.
        if (bus == 0) {
            return { CapabilityResult::GpioPinNotAllowed,
                     "I2C bus 0 is reserved for internal hardware" };
        }
    }

    if (!m.capabilities.nvs_namespace.empty()) {
        if (!nvsNamespaceBound(m.id, m.capabilities.nvs_namespace)) {
            return { CapabilityResult::NvsNamespaceInvalid,
                     "nvs_namespace must start with '" + nvsNamespacePrefix(m.id) +
                         "', use [a-z0-9_] and have at most " +
                         std::to_string(NVS_NAMESPACE_MAX_LEN) + " chars" };
        }
    } else if (!m.capabilities.rmem.empty()) {
        return { CapabilityResult::MissingNvsNamespace,
                 "nvs_namespace required when persistent state used" };
    }

    for (const auto& uuid : m.capabilities.ble_service_uuids) {
        if (!isValidUuid128(uuid)) {
            return { CapabilityResult::BleServiceUuidInvalid,
                     "ble_service_uuid '" + uuid +
                         "' not a 128-bit lowercase UUID" };
        }
        uint8_t bytes[BLE_UUID_BYTES] = {};
        if (bleUuidFromText(uuid, bytes) && bleServiceUuidReserved(bytes)) {
            return { CapabilityResult::BleServiceUuidConflict,
                     "ble_service_uuid '" + uuid + "' is reserved by the firmware" };
        }
    }

    if (m.capabilities.provides.size() > EXT_FEATURE_MAX_PER_PLUGIN) {
        return { CapabilityResult::FeatureNameInvalid,
                 "provides exceeds " + std::to_string(EXT_FEATURE_MAX_PER_PLUGIN) +
                     " entries" };
    }
    for (const std::string& name : m.capabilities.provides) {
        if (!isValidExtFeatureName(name.c_str())) {
            return { CapabilityResult::FeatureNameInvalid,
                     "provides entry '" + name + "' must be [a-z][a-z0-9_]*, 1-" +
                         std::to_string(EXT_FEATURE_NAME_MAX - 1) + " chars" };
        }
    }

    if (m.capabilities.message_types.size() > MESSAGE_TYPES_MAX) {
        return { CapabilityResult::MessageTypeInvalid,
                 "message_types exceeds " + std::to_string(MESSAGE_TYPES_MAX) + " entries" };
    }
    for (const std::string& mime : m.capabilities.message_types) {
        if (mime.empty() || mime.size() >= HOST_MSG_MIME_MAX) {
            return { CapabilityResult::MessageTypeInvalid,
                     "message_types entries must be 1-" + std::to_string(HOST_MSG_MIME_MAX - 1) + " chars" };
        }
    }

    if (m.capabilities.uart_trigger) {
        const uint8_t pin = m.capabilities.uart_trigger->rx_pin;
        if (!m.capabilities.uart || !gpio_policy::isAllowed(pin) || !manifestGrantsPin(m.capabilities, pin)) {
            return { CapabilityResult::UartTriggerInvalid,
                     "uart_trigger needs 'uart' and its rx pin granted" };
        }
    }
    if (m.capabilities.gpio_trigger) {
        const uint8_t pin = m.capabilities.gpio_trigger->pin;
        const std::string name = "gpio_trigger pin " + std::to_string(pin);
        if (gpio_policy::isBlocked(pin)) {
            return { CapabilityResult::GpioTriggerInvalid, name + " is reserved by firmware hardware" };
        }
        if (!gpio_policy::isAllowed(pin)) {
            return { CapabilityResult::GpioTriggerInvalid, name + " not on plugin whitelist" };
        }
        if (!manifestGrantsPin(m.capabilities, pin)) {
            return { CapabilityResult::GpioTriggerInvalid,
                     name + " not granted: needs 'grove', 'sao' or an entry in gpio_pins" };
        }
        if (m.capabilities.uart_trigger && m.capabilities.uart_trigger->rx_pin == pin) {
            return { CapabilityResult::GpioTriggerInvalid, name + " is the rx pin of uart_trigger" };
        }
    }

    return { CapabilityResult::Ok, {} };
}

bool manifestGrantsPin(const PluginCapabilities& cap, uint8_t pin)
{
    if (cap.grove && (pin == 2 || pin == 3)) return true;
    if (cap.sao   && (pin == 15 || pin == 16)) return true;
    for (uint8_t allowed : cap.gpio_pins) if (allowed == pin) return true;
    for (uint8_t allowed : cap.pwm_pins)  if (allowed == pin) return true;
    for (uint8_t allowed : cap.adc_pins)  if (allowed == pin) return true;
    return false;
}

std::string hostApiLevelText(const HostApiLevel& level)
{
    return std::to_string(level.major) + "." + std::to_string(level.minor) + "." + std::to_string(level.patch);
}

std::string hostApiLevelMismatchText(const HostApiLevel& level)
{
    return "plugin needs host API " + hostApiLevelText(level) + ", firmware provides " + HOST_API_LEVEL_STR;
}

/// Negative, 0 or positive as the level is below, at or above the firmware's.
static int compareToHost(const HostApiLevel& level)
{
    return core::compareVersions(hostApiLevelText(level).c_str(), HOST_API_LEVEL_STR);
}

bool hostApiLevelSupported(const HostApiLevel& level)
{
    return level.major == HOST_API_LEVEL_MAJOR && compareToHost(level) <= 0;
}

bool hostApiLevelOlder(const HostApiLevel& level)
{
    return level.major == HOST_API_LEVEL_MAJOR && compareToHost(level) < 0;
}

std::string nvsNamespacePrefix(const std::string& id)
{
    return (NVS_PLUGIN_PREFIX + id).substr(0, NVS_NAMESPACE_MAX_LEN);
}

std::string nvsNamespaceFor(const std::string& id, const PluginManifest& m)
{
    const std::string& ns = m.capabilities.nvs_namespace;
    return nvsNamespaceBound(id, ns) ? ns : nvsNamespacePrefix(id);
}

bool nvsNamespaceConflict(const std::string& id, const std::string& ns,
                          const std::string& other_id, const std::string& other_ns)
{
    if (ns != other_ns) return false;
    return ns != nvsNamespacePrefix(id) || ns == nvsNamespacePrefix(other_id);
}

bool nvsNamespaceBound(const std::string& id, const std::string& ns)
{
    if (ns.size() > NVS_NAMESPACE_MAX_LEN) return false;
    for (char c : ns) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
        if (!ok) return false;
    }
    return ns.rfind(nvsNamespacePrefix(id), 0) == 0;
}

}  // namespace cdc::plugin_manager
