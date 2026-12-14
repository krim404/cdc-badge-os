#include "plugin_manager/PluginInfoView.h"
#include "plugin_manager/CapabilityChecker.h"
#include "plugin_manager/PluginManager.h"
#include "plugin_manager/PluginStorage.h"
#include "plugin_manager/host_api.h"
#include "cdc_ui/I18n.h"

#include <sys/stat.h>
#include <cstdio>
#include "esp_attr.h"

namespace cdc::plugin_manager {

static std::string default_lang_value(const std::map<std::string, std::string>& by_lang,
                                      const std::string& dflt_lang)
{
    if (by_lang.empty()) return {};
    auto it = by_lang.find(dflt_lang);
    if (it != by_lang.end()) return it->second;
    return by_lang.begin()->second;
}

bool PluginInfoView::loadForPluginId(const std::string& id)
{
    auto mf = PluginManager::instance().getManifest(id);
    if (!mf) return false;

    std::string name = id;
    std::string desc;
    if (auto it = mf->i18n_meta.find("name"); it != mf->i18n_meta.end()) {
        name = default_lang_value(it->second.by_lang, mf->default_language);
    }
    if (auto it = mf->i18n_meta.find("description"); it != mf->i18n_meta.end()) {
        desc = default_lang_value(it->second.by_lang, mf->default_language);
    }

    struct stat st;
    long wasm_bytes = 0;
    if (stat(PluginStorage::wasmPath(id).c_str(), &st) == 0) {
        wasm_bytes = static_cast<long>(st.st_size);
    }

    const PluginCapabilities& c = mf->capabilities;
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
    if (hostApiLevelOlder(mf->api_level_major, mf->api_level_minor)) {
        apiWarning = std::string(cdc::ui::tr("core.plugin_api_older")) + " " + HOST_API_LEVEL_STR + "\n";
    }

    EXT_RAM_BSS_ATTR static char buf[768];
    std::snprintf(buf, sizeof(buf),
                  "%s\n\nVersion: %s\nAuthor:  %s\nAPI:     %s\n%sMemory:  %u KB\nWASM:    %ld B\n\n"
                  "%s:\n%s\n\n%s",
                  name.c_str(),
                  mf->version.c_str(),
                  mf->author.c_str(),
                  mf->host_api_level_min.c_str(),
                  apiWarning.c_str(),
                  static_cast<unsigned>(mf->linear_memory_kb),
                  wasm_bytes,
                  cdc::ui::tr("core.plugin_permissions"),
                  perms.empty() ? "-" : perms.c_str(),
                  desc.c_str());

    body_ = buf;
    init(name.c_str(), body_.c_str());
    return true;
}

}  // namespace cdc::plugin_manager
