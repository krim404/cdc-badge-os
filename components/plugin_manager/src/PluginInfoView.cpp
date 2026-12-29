#include "plugin_manager/PluginInfoView.h"
#include "plugin_manager/CapabilityChecker.h"
#include "plugin_manager/PluginListView.h"
#include "plugin_manager/PluginManager.h"
#include "plugin_manager/PluginStorage.h"
#include "plugin_manager/host_api.h"
#include "cdc_core/Cp437.h"
#include "cdc_core/Raii.h"
#include "cdc_ui/I18n.h"

#include <cstdio>
#include <string>

namespace cdc::plugin_manager {

namespace {

/**
 * \brief Readable name of a capability or resource id of the permission
 *        summary, in the UI language; the id itself when it has no label.
 */
std::string capabilityLabel(const std::string& id)
{
    const std::string key = "core.cap_" + id;
    const char* label = cdc::ui::tr(key.c_str());
    return label[0] == '?' ? id : std::string(label);
}

/// Bytes of one manifest field on the detail lines, terminator included: a
/// labelled field fits on one display line of the view.
constexpr size_t HEADER_FIELD_SIZE = 32;

/**
 * \brief One manifest text as a single bounded CP437 line without control
 *        bytes, so the header keeps its line count and length.
 */
std::string headerField(const std::string& utf8)
{
    char out[HEADER_FIELD_SIZE];
    cdc::core::cp437::displaySafe(utf8.c_str(), out, sizeof(out));
    return out;
}

}  // namespace

std::string capabilityLabels(const std::string& ids)
{
    std::string out;
    size_t start = 0;
    while (start < ids.size()) {
        size_t end = ids.find(' ', start);
        if (end == std::string::npos) end = ids.size();
        if (end > start) {
            if (!out.empty()) out += ", ";
            out += capabilityLabel(ids.substr(start, end - start));
        }
        start = end + 1;
    }
    return out;
}

std::optional<PluginStorage::Fingerprint> PluginInfoView::loadForPluginId(const std::string& id,
                                                                          PluginManifest& mf)
{
    std::string meta;
    std::string binary;
    if (!cdc::core::readFile(PluginStorage::metaPath(id).c_str(), PluginManifest::MAX_BYTES, meta) ||
        !cdc::core::readFile(PluginStorage::binaryPath(id).c_str(), PluginStorage::MAX_BINARY_BYTES, binary)) {
        return std::nullopt;
    }
    auto parsed = PluginManager::parseManifest(meta, id);
    if (!parsed) return std::nullopt;
    mf = std::move(*parsed);
    loadForManifest(mf, static_cast<long>(binary.size()), std::string());
    return PluginStorage::fingerprintOf(binary, meta);
}

void PluginInfoView::loadForManifest(const PluginManifest& mf, long wasm_bytes,
                                     const std::string& extra)
{
    const std::string& id = mf.id;
    const std::string& lang = cdc::ui::I18n::instance().getLanguageCode();
    const LangTable overlay = PluginManager::metaOverlay(id);
    const std::string* nameText = mf.localizedMeta("name", lang, overlay);
    const std::string* descText = mf.localizedMeta("description", lang, overlay);
    // Manifest texts are UTF-8, the panel draws CP437. The permission list comes
    // first, no manifest text precedes it in the body; every field below it is
    // one bounded line.
    const std::string name = headerField(nameText ? *nameText : id);
    const std::string desc = descText ? cdc::core::cp437::fromUtf8(descText->c_str()) : std::string();
    const std::string author = headerField(mf.author);
    const std::string version = headerField(mf.version);
    const std::string apiMin = headerField(mf.host_api_level_min);

    const PluginCapabilities& c = mf.capabilities;
    std::string perms = requestedCapabilityNames(c);
    auto addResource = [&perms](bool on, const char* name) {
        if (on) { if (!perms.empty()) perms += ' '; perms += name; }
    };
    addResource(!c.gpio_pins.empty() || !c.pwm_pins.empty() || !c.adc_pins.empty(), "gpio");
    addResource(!c.i2c_bus.empty(), "i2c");
    addResource(!c.rmem.empty() || !c.ecc.empty(), "secure_element");
    addResource(!c.ble_service_uuids.empty(), "ble_services");
    addResource(!c.message_types.empty(), "messages");
    addResource(!c.provides.empty(), "provides");

    std::string apiWarning;
    if (hostApiLevelOlder(mf.api_level)) {
        apiWarning = std::string(cdc::ui::tr("core.plugin_api_older")) + " " + HOST_API_LEVEL_STR + "\n";
    }

    std::string permLabels = capabilityLabels(perms);
    if (c.uart_trigger) permLabels += "\n" + capabilityLabel("uart_trigger");
    if (c.gpio_trigger) {
        char line[64];
        std::snprintf(line, sizeof(line), cdc::ui::tr("core.cap_gpio_trigger"),
                      static_cast<unsigned>(c.gpio_trigger->pin));
        permLabels += std::string("\n") + line;
    }
    const auto line = [](const char* label, const std::string& value) {
        return std::string(label) + ": " + value + "\n";
    };
    body_ = std::string(cdc::ui::tr("core.plugin_permissions")) + ":\n" +
            (permLabels.empty() ? "-" : permLabels) + "\n\n" + name + "\n" +
            line(cdc::ui::tr("core.plugin_version"), version) +
            line(cdc::ui::tr("core.plugin_author"), author) +
            line(cdc::ui::tr("core.plugin_api"), apiMin) +
            apiWarning +
            line(cdc::ui::tr("core.plugin_memory"), std::to_string(mf.linear_memory_kb) + " KB") +
            line("WASM", std::to_string(wasm_bytes) + " B") + "\n" + extra + desc;
    init(name.c_str(), body_.c_str());
    uint8_t icon[cdc::ui::ICON_BYTES];
    pluginIconBitmap(&mf, icon);
    setTitleIcon(icon);
}

}  // namespace cdc::plugin_manager
