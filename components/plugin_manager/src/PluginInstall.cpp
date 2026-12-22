#include "plugin_manager/PluginInstall.h"
#include "plugin_manager/CapabilityChecker.h"
#include "plugin_manager/PluginManager.h"
#include "plugin_manager/PluginSerialCommands.h"
#include "plugin_manager/PluginStorage.h"
#include "cdc_core/Raii.h"

#include <cstdio>

namespace cdc::plugin_manager {

std::string pluginFilePath(const std::string& id, PluginFileKind kind)
{
    switch (kind) {
        case PluginFileKind::Wasm: return PluginStorage::wasmPath(id);
        case PluginFileKind::Aot:  return PluginStorage::aotPath(id);
        case PluginFileKind::Meta: return PluginStorage::metaPath(id);
        case PluginFileKind::Lang: return PluginStorage::langPath(id);
    }
    return {};
}

std::string stagedPath(const std::string& target)
{
    return target + kStagedSuffix;
}

bool hasRoomFor(uint64_t bytes)
{
    uint64_t free_bytes = 0;
    uint64_t total_bytes = 0;
    return PluginStorage::stats(free_bytes, total_bytes) && bytes <= free_bytes;
}

ManifestCheck checkStagedManifest(const std::string& path, const std::string& id,
                                  PluginManifest& manifest, std::string& detail)
{
    auto parsed = PluginManager::readManifest(path, id);
    if (!parsed) return ManifestCheck::Invalid;
    const CapabilityCheckResult check = CapabilityChecker::validate(*parsed);
    if (!check.ok()) {
        detail = check.detail;
        return check.result == CapabilityResult::ApiLevelMismatch ? ManifestCheck::ApiLevel : ManifestCheck::Rejected;
    }
    manifest = std::move(*parsed);
    return ManifestCheck::Ok;
}

bool commitPluginFile(const std::string& id, PluginFileKind kind, const std::string& staged)
{
    auto& mgr = PluginManager::instance();
    const bool binary = kind == PluginFileKind::Wasm || kind == PluginFileKind::Aot;
    if (binary) {
        if (mgr.hasActivePlugin() && mgr.activePluginId() == id) mgr.unloadFromRam(id);
        const PluginFileKind other = kind == PluginFileKind::Wasm ? PluginFileKind::Aot : PluginFileKind::Wasm;
        std::remove(pluginFilePath(id, other).c_str());
    }
    if (!::cdc::core::commitFile(staged.c_str(), pluginFilePath(id, kind).c_str())) return false;

    if (kind == PluginFileKind::Lang) requestLangReload();
    if (binary) {
        const auto mf = mgr.getManifest(id);
        if (mf && mf->capabilities.background) mgr.reloadBackgroundPlugin(id);
    }
    return true;
}

}  // namespace cdc::plugin_manager
