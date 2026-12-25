/**
 * \file LanguageDownload.h
 * \brief On-badge language download: loads the language catalog
 *        (LanguageCatalog.h) over HTTPS, installs a language from it as
 *        `lang_<code>.json` in cdc::ui::I18n::OVERLAY_DIR, with its keyboard
 *        map as `kbd_<code>.json` when the catalog lists one, and makes it the
 *        active language unless the install was started without activation.
 *
 * The source is an https base URL. Its default is FEATURE_LANG_CATALOG_URL
 * with the firmware version (languageSource()); another one is stored as given
 * in NVS namespace `lang_dl`, key `source`, which exists only while it differs
 * from the default.
 *
 * An install job loads the catalog (ShopJob.h), then downloads the language
 * file and then the keyboard map, each unless the badge has it already: a file
 * in OVERLAY_DIR with the catalog's size and SHA-256, or a compiled-in
 * language or map without a file. A file is staged as `<name>.partial` and
 * committed only after it matched the catalog. Once the job is done,
 * process() activates the language (cdc::ui::I18n::activateLanguage()), which
 * closes the open views, and shows a toast with the result; while a
 * confirmation view is open the activation waits. An install without activation only rescans the languages.
 *
 * The badge keeps one downloaded language: NVS key `file` of namespace
 * `lang_dl` holds the code of the language file this downloader wrote.
 * Activating another language from the catalog removes that language file and
 * its keyboard map first. Files of another origin (serial upload) are never
 * removed, unless the downloader replaced them, and neither are the files of
 * an install without activation.
 *
 * Main task only, except where noted.
 */

#pragma once

#include "plugin_manager/LanguageCatalog.h"
#include "plugin_manager/ShopJob.h"

#include <cstdint>
#include <string>
#include <vector>

namespace cdc::plugin_manager {

class LanguageDownload : public shop::ShopJob {
public:
    using Phase = shop::Phase;
    using Error = shop::Error;

    /// Activation of the language of the last install job.
    enum class Activation : uint8_t {
        None,     ///< No install job finished.
        Pending,  ///< Waits for process(), e.g. while a confirmation is open.
        Done,
        Failed,   ///< The language file did not load.
    };

    static LanguageDownload& instance();

    /// \return The catalog source setting.
    shop::SourceSetting& source() { return source_; }

    /// \brief Starts loading the catalog.
    Error startCatalog();
    /**
     * \brief Starts installing language \p code from a fresh catalog.
     * \param activate true to make the language active once it is installed.
     */
    Error startInstall(const std::string& code, bool activate = true);

    /// \return Entries of the last loaded catalog; read only while !busy().
    const std::vector<shop::LanguageEntry>& catalog() const { return catalog_; }
    /// \return Catalog entry of the install job; valid from Phase::Download.
    const shop::LanguageEntry& jobEntry() const { return entry_; }
    /// \return true if the badge has language \p code: a file in OVERLAY_DIR
    ///         or a compiled-in language (cdc::ui::I18n::availableOverlayLanguages()).
    static bool isInstalled(const std::string& code);
    /// \return Activation of the language of the last install job.
    Activation activation() const { return activation_; }

    /// \brief Main task, once per loop pass: runs the job's file system step,
    ///        then a pending activation.
    void process() override;

private:
    LanguageDownload();

    void resetJob() override;
    Error parseCatalog(const char* text, size_t len, const std::string& url) override;
    Error install() override;
    void finishJob() override;
    Error fetch(const shop::CatalogFile& file, const std::string& path, bool builtin, const char* label,
                bool& wrote);
    Error checkLocal(const shop::CatalogFile& file, const std::string& path, bool builtin, bool& needed);
    Error prepare(uint32_t size);
    Error commit(const std::string& path);
    void activate();
    void removeOtherDownload();

    shop::SourceSetting source_;
    std::string jobCode_;
    bool activate_ = true;
    std::vector<shop::LanguageEntry> catalog_;
    shop::LanguageEntry entry_;
    bool wrote_ = false;
    Activation activation_ = Activation::None;
};

}  // namespace cdc::plugin_manager
