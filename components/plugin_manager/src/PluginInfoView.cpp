#include "plugin_manager/PluginInfoView.h"
#include "plugin_manager/CapabilityChecker.h"
#include "plugin_manager/PluginListView.h"
#include "plugin_manager/PluginManager.h"
#include "plugin_manager/PluginStorage.h"
#include "plugin_manager/host_api.h"
#include "cdc_core/Cp437.h"
#include "cdc_ui/I18n.h"

#include <sys/stat.h>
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

/// Bytes of one manifest field on the header lines, terminator included.
constexpr size_t HEADER_FIELD_SIZE = 48;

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

bool PluginInfoView::loadForPluginId(const std::string& id)
{
    auto mf = PluginManager::instance().getManifest(id);
    if (!mf) return false;

    struct stat st;
    long wasm_bytes = 0;
    if (stat(PluginStorage::wasmPath(id).c_str(), &st) == 0) {
        wasm_bytes = static_cast<long>(st.st_size);
    }
    loadForManifest(*mf, wasm_bytes, std::string());
    return true;
}

void PluginInfoView::loadForManifest(const PluginManifest& mf, long wasm_bytes,
                                     const std::string& extra)
{
    const std::string& id = mf.id;
    const std::string& lang = cdc::ui::I18n::instance().getLanguageCode();
    const LangTable overlay = PluginManager::metaOverlay(id);
    const std::string* nameText = mf.localizedMeta("name", lang, overlay);
    const std::string* descText = mf.localizedMeta("description", lang, overlay);
    // Manifest texts are UTF-8, the panel draws CP437. Every field above the
    // permission list is one bounded line.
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

    std::string apiWarning;
    if (hostApiLevelOlder(mf.api_level)) {
        apiWarning = std::string(cdc::ui::tr("core.plugin_api_older")) + " " + HOST_API_LEVEL_STR + "\n";
    }

    const std::string permLabels = capabilityLabels(perms);
    const auto line = [](const char* label, const std::string& value) {
        return std::string(label) + ": " + value + "\n";
    };
    body_ = name + "\n\n" +
            line(cdc::ui::tr("core.plugin_version"), version) +
            line(cdc::ui::tr("core.plugin_author"), author) +
            line(cdc::ui::tr("core.plugin_api"), apiMin) +
            apiWarning +
            line(cdc::ui::tr("core.plugin_memory"), std::to_string(mf.linear_memory_kb) + " KB") +
            line("WASM", std::to_string(wasm_bytes) + " B") + "\n" +
            cdc::ui::tr("core.plugin_permissions") + ":\n" +
            (permLabels.empty() ? "-" : permLabels) + "\n\n" + extra + desc;
    init(name.c_str(), body_.c_str());
    uint8_t icon[cdc::ui::ICON_BYTES];
    pluginIconBitmap(&mf, icon);
    setTitleIcon(icon);
}

}  // namespace cdc::plugin_manager
