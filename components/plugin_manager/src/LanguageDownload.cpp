#include "plugin_manager/LanguageDownload.h"
#include "plugin_manager/PluginInstall.h"
#include "plugin_manager/PluginManager.h"
#include "plugin_manager/PluginStorage.h"
#include "cdc_core/feature_flags.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/LanguageCode.h"
#include "cdc_ui/LayoutSetting.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_views/ToastView.h"
#include "cdc_log.h"

#include "esp_attr.h"
#include "nvs.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <sys/stat.h>

namespace cdc::plugin_manager {

namespace {

constexpr const char* TAG = "LANG_DL";

constexpr const char* kNvsNs        = "lang_dl";
constexpr const char* kNvsKeySource = "source";
constexpr const char* kNvsKeyFile   = "file";

/// fileLabel() of the language file and of the keyboard map.
constexpr const char* kFileLabel = "lang";
constexpr const char* kMapLabel = "kbd";
/// Mode of a created language directory.
constexpr mode_t kDirMode = 0777;

constexpr size_t kWorkerStackBytes = 20u * 1024u;
EXT_RAM_BSS_ATTR StackType_t s_workerStack[kWorkerStackBytes / sizeof(StackType_t)];
StaticTask_t s_workerTcb;

/// \return Path of the language file of \p code.
std::string languagePath(const std::string& code)
{
    return ui::I18n::overlayPath(ui::I18n::LANGUAGE_FILE_PREFIX, code);
}

}  // namespace

bool LanguageDownload::isInstalled(const std::string& code)
{
    const auto& langs = ui::I18n::instance().availableOverlayLanguages();
    return std::any_of(langs.begin(), langs.end(), [&](const ui::OverlayLanguage& l) { return l.code == code; });
}

LanguageDownload& LanguageDownload::instance()
{
    static LanguageDownload job;
    return job;
}

LanguageDownload::LanguageDownload()
    : ShopJob({"lang_dl", s_workerStack, sizeof(s_workerStack) / sizeof(StackType_t), &s_workerTcb}),
      source_(kNvsNs, kNvsKeySource, shop::languageSource(FEATURE_LANG_CATALOG_URL, APP_VERSION))
{
}

LanguageDownload::Error LanguageDownload::startCatalog()
{
    return startInstall(std::string());
}

LanguageDownload::Error LanguageDownload::startInstall(const std::string& code, bool activate)
{
    if (busy()) return Error::Busy;
    jobCode_ = code;
    activate_ = activate;
    return begin(shop::catalogUrl(source_.get().c_str()));
}

void LanguageDownload::resetJob()
{
    entry_ = shop::LanguageEntry{};
    wrote_ = false;
    activation_ = Activation::None;
}

LanguageDownload::Error LanguageDownload::parseCatalog(const char* text, size_t len, const std::string& url)
{
    std::vector<shop::LanguageEntry> entries;
    if (!shop::parseLanguageCatalog(text, len, url, entries)) return Error::CatalogInvalid;
    catalog_ = std::move(entries);
    return Error::None;
}

LanguageDownload::Error LanguageDownload::install()
{
    if (jobCode_.empty()) return Error::None;
    const shop::LanguageEntry* found = shop::findLanguage(catalog_, jobCode_);
    if (!found) return Error::NotInCatalog;
    entry_ = *found;
    setPhase(Phase::Download);
    const Error err = fetch(entry_.file, languagePath(entry_.code), isInstalled(entry_.code), kFileLabel, wrote_);
    if (err != Error::None || !entry_.kbd.present()) return err;
    bool mapWritten = false;
    return fetch(entry_.kbd, ui::LayoutSetting::mapPath(entry_.code),
                 ui::LayoutSetting::isBuiltin(entry_.code), kMapLabel, mapWritten);
}

/**
 * \brief Worker: installs one file of the job at \p path unless the badge has it.
 * \param builtin The badge has the file compiled in.
 * \param wrote Set when the file was written.
 */
LanguageDownload::Error LanguageDownload::fetch(const shop::CatalogFile& file, const std::string& path, bool builtin,
                                                const char* label, bool& wrote)
{
    bool needed = false;
    Error err = runOnMain([&] { return checkLocal(file, path, builtin, needed); });
    if (err != Error::None || !needed) return err;
    err = runOnMain([&] { return prepare(file.size); });
    if (err != Error::None) return err;
    err = download(file, stagedPath(path), label);
    if (err != Error::None) return err;
    err = runOnMain([&] { return commit(path); });
    wrote = err == Error::None;
    return err;
}

/// Main task: a download is needed unless the file on the badge matches the
/// catalog or, without a file, the badge has it compiled in.
LanguageDownload::Error LanguageDownload::checkLocal(const shop::CatalogFile& file, const std::string& path,
                                                     bool builtin, bool& needed)
{
    if (PluginStorage::hostActive()) return Error::MscActive;
    auto fp = core::openFile(path.c_str(), "rb");
    if (!fp) {
        needed = !builtin;
        return Error::None;
    }
    uint8_t* buf = chunk();
    if (!buf) return Error::NoMemory;
    shop::FileVerifier verifier(file);
    bool fits = true;
    size_t n = 0;
    while (fits && (n = std::fread(buf, 1, kChunkBytes, fp.get())) > 0) fits = verifier.update(buf, n);
    needed = !fits || std::ferror(fp.get()) || verifier.finish() != shop::FileVerifier::Result::Ok;
    return Error::None;
}

/// Main task: the volume is free, has room for \p size bytes and holds the language directory.
LanguageDownload::Error LanguageDownload::prepare(uint32_t size)
{
    if (PluginStorage::hostActive()) return Error::MscActive;
    if (!hasRoomFor(size)) return Error::NoSpace;
    if (mkdir(ui::I18n::OVERLAY_DIR, kDirMode) != 0 && errno != EEXIST) {
        LOG_E(TAG, "creating %s failed: errno %d", ui::I18n::OVERLAY_DIR, errno);
        return Error::Storage;
    }
    return Error::None;
}

/// Main task: moves the staged file over \p path.
LanguageDownload::Error LanguageDownload::commit(const std::string& path)
{
    if (PluginStorage::hostActive()) return Error::Storage;
    if (!core::commitFile(stagedPath(path).c_str(), path.c_str())) return Error::Storage;
    return Error::None;
}

/// Main task: removes the staged files of a failed install; queues the
/// activation, or rescans the languages and applies the keyboard layouts for
/// an install without one.
void LanguageDownload::finishJob()
{
    if (jobCode_.empty()) return;
    if (result_ == Error::None) {
        if (activate_) {
            activation_ = Activation::Pending;
        } else {
            ui::I18n::instance().rescanLanguages();
            ui::LayoutSetting::applyAll();
        }
        return;
    }
    if (!entry_.code.empty()) {
        // A file that was never staged is absent; its remove fails harmlessly.
        (void)std::remove(stagedPath(languagePath(entry_.code)).c_str());
        (void)std::remove(stagedPath(ui::LayoutSetting::mapPath(entry_.code)).c_str());
    }
    LOG_W(TAG, "install %s failed: %s %s", jobCode_.c_str(), shop::errorToken(result_), detail_.c_str());
}

void LanguageDownload::process()
{
    ShopJob::process();
    if (activation_ == Activation::Pending && !busy()) activate();
}

/// Main task: makes the installed language active unless a confirmation is open,
/// and reports the result on the main menu the activation leads to.
void LanguageDownload::activate()
{
    if (ui::ViewStack::instance().hasConfirmation()) return;
    removeOtherDownload();
    bool ok = false;
    {
        // The translation table changes only under the stack mutex.
        ui::ViewStack::Guard guard(ui::ViewStack::Guard::WAIT_FOREVER);
        ok = ui::I18n::instance().activateLanguage(entry_.code.c_str());
    }
    PluginManager::instance().reloadActiveLangOverlay();
    activation_ = ok ? Activation::Done : Activation::Failed;
    if (!ok) {
        LOG_E(TAG, "language %s did not load", entry_.code.c_str());
        ui::showToastError(ui::tr("core.failed"));
        return;
    }
    const std::string text = std::string(ui::tr("core.shop_installed_version")) + ": " +
                             ui::I18n::instance().languageName(entry_.code.c_str());
    ui::showToastSuccess(text.c_str());
}

/**
 * \brief Main task: removes the file of the language the downloader wrote
 *        before, unless it is the job's language, and records the file the
 *        job wrote.
 */
void LanguageDownload::removeOtherDownload()
{
    core::NvsScope nvs(kNvsNs, NVS_READWRITE);
    if (nvs.status() != ESP_OK) {
        LOG_W(TAG, "download record not readable");
        return;
    }
    char prev[ui::kMaxLanguageCodeLen + 1] = {};
    size_t len = sizeof(prev);
    const bool hasPrev = nvs_get_str(nvs, kNvsKeyFile, prev, &len) == ESP_OK;
    const bool other = hasPrev && entry_.code != prev;
    if (other && ui::isValidLanguageCode(prev)) {
        for (const std::string& path : {languagePath(prev), ui::LayoutSetting::mapPath(prev)}) {
            if (std::remove(path.c_str()) != 0 && errno != ENOENT) {
                LOG_W(TAG, "removing %s failed: errno %d", path.c_str(), errno);
            }
        }
    }
    esp_err_t err = ESP_OK;
    if (wrote_) {
        err = nvs_set_str(nvs, kNvsKeyFile, entry_.code.c_str());
    } else if (other) {
        err = nvs_erase_key(nvs, kNvsKeyFile);
    }
    if (err == ESP_OK) err = nvs.commit();
    if (err != ESP_OK) LOG_W(TAG, "download record not stored: %s", esp_err_to_name(err));
}

}  // namespace cdc::plugin_manager
