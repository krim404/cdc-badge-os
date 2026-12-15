/**
 * \file
 * \brief Resolving and running menu actions by id: built-in actions, module
 *        entries and plugins.
 */

#include "cdc_os_ui/MenuActions.h"
#include "AppUiInternal.h"
#include "cdc_core/Cp437.h"
#include "cdc_core/ModuleRegistry.h"
#include "plugin_manager/PluginCounts.h"
#include "plugin_manager/PluginListView.h"
#include "plugin_manager/PluginManager.h"

#include <cstdio>
#include <cstring>
#include <string>
#include "esp_attr.h"

namespace cdc::ui {

namespace {

constexpr core::MenuLocation MODULE_LOCATIONS[] = {
    core::MenuLocation::MAIN_MENU,      core::MenuLocation::TOOLS_MENU,
    core::MenuLocation::SETTINGS_MENU,  core::MenuLocation::BLUETOOTH_MENU,
    core::MenuLocation::WIFI_MENU,      core::MenuLocation::USB_MENU,
    core::MenuLocation::EXPERT_MENU,
};
/// Module entries read per location; the menus show at most this many.
constexpr uint8_t MODULE_ITEMS_MAX = 16;
// UI task only.
EXT_RAM_BSS_ATTR core::ModuleMenuItem s_moduleItems[MODULE_ITEMS_MAX];

/** \brief The module entry \p id of a started module, nullptr if none has it. */
const core::ModuleMenuItem* findModuleItem(const char* id) {
    auto& reg = core::ModuleRegistry::instance();
    for (core::MenuLocation loc : MODULE_LOCATIONS) {
        const uint8_t n = reg.getMenuItems(loc, s_moduleItems, MODULE_ITEMS_MAX);
        for (uint8_t i = 0; i < n; ++i) {
            if (s_moduleItems[i].id && std::strcmp(s_moduleItems[i].id, id) == 0) return &s_moduleItems[i];
        }
    }
    return nullptr;
}

/** \brief The plugin id of a plugin action id, nullptr if \p id is none. */
const char* pluginIdOf(const char* id) {
    constexpr size_t PREFIX_LEN = sizeof(PLUGIN_ID_PREFIX) - 1;
    if (std::strncmp(id, PLUGIN_ID_PREFIX, PREFIX_LEN) != 0) return nullptr;
    const char* pluginId = id + PREFIX_LEN;
    return plugin_manager::isValidPluginId(pluginId) ? pluginId : nullptr;
}

void copyLabel(ResolvedAction& out, const char* cp437) {
    std::snprintf(out.label, sizeof(out.label), "%s", cp437 ? cp437 : "");
}

} // namespace

const char* menuActionLabel(const MenuAction& action) {
    return action.stateLabel ? action.stateLabel() : tr(action.labelKey);
}

bool resolveMenuAction(const char* id, ResolvedAction& out) {
    if (!id) return false;
    out.icon = IconId::NONE;
    out.hasBitmap = false;
    out.count = 0;
    if (const MenuAction* a = MenuActionTable::find(id)) {
        copyLabel(out, tr(a->labelKey));
        out.icon = a->icon;
        return true;
    }
    if (const char* pluginId = pluginIdOf(id)) {
        const auto mf = plugin_manager::PluginManager::instance().getManifest(pluginId);
        if (!mf) return false;
        core::cp437::displaySafe(mf->displayName().c_str(), out.label, sizeof(out.label));
        plugin_manager::pluginIconBitmap(&*mf, out.bitmap);
        out.hasBitmap = true;
        out.count = plugin_manager::PluginCounts::instance().get(pluginId);
        return true;
    }
    if (const core::ModuleMenuItem* item = findModuleItem(id)) {
        copyLabel(out, item->label);
        return true;
    }
    return false;
}

bool runMenuAction(const char* id) {
    if (!id) return false;
    if (const MenuAction* a = MenuActionTable::find(id)) {
        a->run();
        return true;
    }
    if (const char* pluginId = pluginIdOf(id)) {
        if (!plugin_manager::PluginManager::instance().getManifest(pluginId)) return false;
        plugin_manager::startPluginWithConfirmation(pluginId);
        return true;
    }
    if (const core::ModuleMenuItem* item = findModuleItem(id)) {
        openModuleMenuItem(*item);
        return true;
    }
    return false;
}

} // namespace cdc::ui
