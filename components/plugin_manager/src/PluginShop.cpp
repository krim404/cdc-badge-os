#include "plugin_manager/PluginShop.h"
#include "plugin_manager/CapabilityChecker.h"
#include "plugin_manager/PluginInstall.h"
#include "plugin_manager/PluginManager.h"
#include "plugin_manager/PluginStorage.h"
#include "cdc_core/feature_flags.h"
#include "cdc_log.h"

#include "esp_attr.h"

#include <cstdio>
#include <cstring>

namespace cdc::plugin_manager {

namespace {

constexpr const char* TAG = "PLG_SHOP";

constexpr const char* kNvsNs  = "plg_shop";
constexpr const char* kNvsKey = "source";

/// Poll period of the worker while it waits for confirm().
constexpr uint32_t kConfirmPollMs = 100;

constexpr size_t kWorkerStackBytes = 20u * 1024u;
EXT_RAM_BSS_ATTR StackType_t s_workerStack[kWorkerStackBytes / sizeof(StackType_t)];
StaticTask_t s_workerTcb;

constexpr shop::FileKind kFileKinds[] = {shop::FileKind::Meta, shop::FileKind::Wasm, shop::FileKind::Lang};

PluginFileKind toPluginFile(shop::FileKind kind)
{
    switch (kind) {
        case shop::FileKind::Meta: return PluginFileKind::Meta;
        case shop::FileKind::Lang: return PluginFileKind::Lang;
        default:                   return PluginFileKind::Wasm;
    }
}

}  // namespace

PluginShop& PluginShop::instance()
{
    static PluginShop shop;
    return shop;
}

PluginShop::PluginShop()
    : ShopJob({"plg_shop", s_workerStack, sizeof(s_workerStack) / sizeof(StackType_t), &s_workerTcb}),
      source_(kNvsNs, kNvsKey, FEATURE_PLUGIN_SHOP_URL)
{
}

PluginShop::Error PluginShop::startCatalog()
{
    return start(std::string());
}

PluginShop::Error PluginShop::startInstall(const std::string& id)
{
    return start(id);
}

PluginShop::Error PluginShop::start(const std::string& id)
{
    if (busy()) return Error::Busy;
    jobId_ = id;
    return begin(shop::catalogUrl(source_.get().c_str()));
}

void PluginShop::resetJob()
{
    entry_ = shop::CatalogEntry{};
    manifest_ = PluginManifest{};
    decision_.store(Decision::Pending);
}

void PluginShop::confirm(bool install)
{
    decision_.store(install ? Decision::Install : Decision::Decline);
}

PluginShop::Error PluginShop::parseCatalog(const char* text, size_t len, const std::string& url)
{
    std::vector<shop::CatalogEntry> entries;
    if (!shop::parseCatalog(text, len, url, entries)) return Error::CatalogInvalid;
    catalog_ = std::move(entries);
    return Error::None;
}

PluginShop::Error PluginShop::install()
{
    if (jobId_.empty()) return Error::None;
    const shop::CatalogEntry* found = shop::findEntry(catalog_, jobId_);
    if (!found) return Error::NotInCatalog;
    if (!hostApiLevelSupported(found->apiLevel)) {
        detail_ = hostApiLevelMismatchText(found->apiLevel);
        return Error::ApiLevelMismatch;
    }
    entry_ = *found;
    setPhase(Phase::Download);
    Error err = runOnMain([this] { return checkSpace(); });
    if (err != Error::None) return err;
    for (const shop::FileKind kind : kFileKinds) {
        if (!entry_.file(kind).present()) continue;
        if (kind == shop::FileKind::Wasm && !awaitConfirm()) return Error::Declined;
        err = download(entry_.file(kind), stagedFile(kind), shop::fileKindName(kind));
        if (err != Error::None) return err;
        if (kind == shop::FileKind::Meta) {
            err = runOnMain([this] { return checkMeta(); });
            if (err != Error::None) return err;
        }
    }
    return runOnMain([this] { return commitAll(); });
}

/// Worker: waits in Phase::Confirm until confirm() decided. \return true to install.
bool PluginShop::awaitConfirm()
{
    setPhase(Phase::Confirm);
    while (decision_.load() == Decision::Pending) vTaskDelay(pdMS_TO_TICKS(kConfirmPollMs));
    setPhase(Phase::Download);
    return decision_.load() == Decision::Install;
}

std::string PluginShop::stagedFile(shop::FileKind kind) const
{
    return stagedPath(pluginFilePath(entry_.id, toPluginFile(kind)));
}

/// Main task: the plugin volume is free and has room for the files.
PluginShop::Error PluginShop::checkSpace()
{
    return PluginStorage::hostActive()          ? Error::MscActive
         : !hasRoomFor(entry_.totalSize())      ? Error::NoSpace
                                                : Error::None;
}

/// Main task: checks the staged manifest like the install does.
PluginShop::Error PluginShop::checkMeta()
{
    const ManifestCheck check =
        checkStagedManifest(stagedFile(shop::FileKind::Meta), entry_.id, manifest_, detail_);
    switch (check) {
        case ManifestCheck::Ok:       return Error::None;
        case ManifestCheck::Invalid:  return Error::ManifestInvalid;
        case ManifestCheck::ApiLevel: return Error::ApiLevelMismatch;
        case ManifestCheck::Rejected: break;
    }
    return Error::ManifestRejected;
}

/// Main task: commits the staged files in download order.
PluginShop::Error PluginShop::commitAll()
{
    if (PluginStorage::hostActive()) return Error::Storage;
    for (const shop::FileKind kind : kFileKinds) {
        if (!entry_.file(kind).present()) continue;
        if (!commitPluginFile(entry_.id, toPluginFile(kind), stagedFile(kind))) {
            LOG_E(TAG, "%s: committing %s failed", entry_.id.c_str(), shop::fileKindName(kind));
            return Error::Storage;
        }
    }
    return Error::None;
}

/// Main task: removes staged files of a failed install and reports the install.
void PluginShop::finishJob()
{
    const bool install = !jobId_.empty();
    if (install && result_ != Error::None && !entry_.id.empty()) {
        for (const shop::FileKind kind : kFileKinds) {
            // A file that was never staged is absent; its remove fails harmlessly.
            (void)std::remove(stagedFile(kind).c_str());
        }
    }
    if (install && result_ != Error::Declined) {
        const std::string name = entry_.name.empty() ? jobId_ : entry_.name;
        PluginManager::reportSettingsChange(name, result_ == Error::None);
    }
    if (result_ != Error::None) {
        LOG_W(TAG, "job %s failed: %s %s", install ? jobId_.c_str() : "catalog",
              shop::errorToken(result_), detail_.c_str());
    }
}

}  // namespace cdc::plugin_manager
