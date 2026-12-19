/**
 * \file PluginShop.h
 * \brief On-badge plugin shop: loads the catalog of the shop source over HTTPS
 *        and installs a plugin from it with the install steps of the serial
 *        upload (PluginInstall.h).
 *
 * The shop source is an https base URL (ShopCatalog.h). Its default is
 * FEATURE_PLUGIN_SHOP_URL; another one is stored as given in NVS namespace
 * `plg_shop`, key `source`, which exists only while it differs from the
 * default.
 *
 * Every job loads the catalog (ShopJob.h); an install job then downloads the
 * plugin's meta, wasm and optional lang file. The files are staged as
 * `<file>.partial` next to the installed ones and committed only after each
 * file matched the catalog and the manifest passed the install check; the
 * staged files of a failed job are removed. Between the meta and the wasm file
 * the job waits in Phase::Confirm until confirm() decides.
 *
 * Main task only, except where noted.
 */

#pragma once

#include "plugin_manager/PluginManifest.h"
#include "plugin_manager/ShopCatalog.h"
#include "plugin_manager/ShopJob.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace cdc::plugin_manager {

class PluginShop : public shop::ShopJob {
public:
    using Phase = shop::Phase;
    using Error = shop::Error;

    static PluginShop& instance();

    /// \return The shop source setting.
    shop::SourceSetting& source() { return source_; }

    /// \brief Starts loading the catalog.
    Error startCatalog();
    /// \brief Starts installing or updating plugin \p id from a fresh catalog.
    Error startInstall(const std::string& id);
    /**
     * \brief Decides the Confirm step of the install job: \p install continues
     *        with the download, false ends the job with Error::Declined. May
     *        come before the job reaches the step.
     */
    void confirm(bool install);

    /// \return Entries of the last loaded catalog; read only while !busy().
    const std::vector<shop::CatalogEntry>& catalog() const { return catalog_; }
    /// \return Id of the install job, empty for a catalog job.
    const std::string& jobId() const { return jobId_; }
    /// \return Catalog entry of the install job; valid from Phase::Download.
    const shop::CatalogEntry& jobEntry() const { return entry_; }
    /// \return Manifest of the staged meta; valid from Phase::Confirm.
    const PluginManifest& stagedManifest() const { return manifest_; }

private:
    enum class Decision : uint8_t { Pending, Install, Decline };

    PluginShop();

    Error start(const std::string& id);
    void resetJob() override;
    Error parseCatalog(const char* text, size_t len, const std::string& url) override;
    Error install() override;
    void finishJob() override;
    bool awaitConfirm();
    Error checkSpace();
    Error checkMeta();
    Error commitAll();
    std::string stagedFile(shop::FileKind kind) const;

    shop::SourceSetting source_;
    std::atomic<Decision> decision_{Decision::Pending};
    std::string jobId_;
    std::vector<shop::CatalogEntry> catalog_;
    shop::CatalogEntry entry_;
    PluginManifest manifest_;
};

}  // namespace cdc::plugin_manager
