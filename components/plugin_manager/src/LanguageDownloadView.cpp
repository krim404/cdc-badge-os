#include "plugin_manager/LanguageDownloadView.h"
#include "plugin_manager/LanguageDownload.h"
#include "ShopUi.h"
#include "cdc_core/Cp437.h"
#include "cdc_ui/AltText.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_views/InfoView.h"
#include "cdc_views/ListView.h"
#include "cdc_views/ToastView.h"

#include <cstdio>
#include <string>
#include <vector>

namespace cdc::plugin_manager {

namespace {

using cdc::ui::tr;

constexpr uint32_t kBytesPerKb = 1024;

/// Texts of the source menu.
const shop::SourceTexts kSourceTexts{"core.lang_dl_source", "core.lang_dl_change", "core.lang_dl_default",
                                     "core.lang_dl_source_prompt", "core.lang_dl_err_source"};

class LangListView : public cdc::ui::ListView {
public:
    void onResume() override;
    void onTick(uint32_t nowMs) override;
    const char* getName() const override { return "LanguageDownloadView"; }
};

class LangProgressView : public cdc::ui::InfoView {
public:
    void onTick(uint32_t nowMs) override;
    const char* getName() const override { return "LanguageDownloadProgress"; }
};

/// One language row; texts in CP437.
struct LangRow {
    std::string code;
    std::string label;  ///< Name and code.
    bool installed = false;
    std::string name;
};

LangListView s_list;
LangProgressView s_progress;

std::vector<LangRow> s_rows;
std::vector<cdc::ui::ListItem> s_items;
std::string s_sourceLabel;
std::string s_statusLabel;
std::string s_progressText;

bool s_loading = false;  ///< The list started the running catalog job.
bool s_activate = true;  ///< An install switches to the language.
LanguageDownload::Error s_loadError = LanguageDownload::Error::None;
LangRow s_jobRow;        ///< Language of the install job the progress page follows.

/// Rebuilds the language rows from the catalog; only while no job runs.
void rebuildRows()
{
    auto& job = LanguageDownload::instance();
    if (job.busy()) return;
    s_rows.clear();
    if (s_loadError != LanguageDownload::Error::None) return;
    for (const auto& e : job.catalog()) {
        LangRow row;
        row.code = e.code;
        row.name = cdc::core::cp437::fromUtf8(e.name.c_str());
        row.installed = LanguageDownload::isInstalled(e.code);
        row.label = row.name + " (" + e.code + ")";
        s_rows.push_back(std::move(row));
    }
}

/// Rebuilds the list: the source row, then the languages or one status row.
void rebuildList()
{
    rebuildRows();
    s_sourceLabel = shop::sourceLabel(LanguageDownload::instance().source(), kSourceTexts);
    s_items.clear();
    s_items.push_back(cdc::ui::ListItem{s_sourceLabel.c_str()});
    if (s_loading) {
        s_statusLabel = tr("core.shop_loading");
    } else if (s_loadError != LanguageDownload::Error::None) {
        s_statusLabel = shop::errorText(s_loadError);
    } else {
        s_statusLabel = tr("core.lang_dl_empty");
    }
    if (s_loading || s_rows.empty()) {
        s_items.push_back(cdc::ui::ListItem{s_statusLabel.c_str()});
    } else {
        for (auto& row : s_rows) {
            s_items.push_back(
                cdc::ui::ListItem{row.label.c_str(), row.installed ? cdc::ui::GLYPH_INSTALLED : uint8_t{0}, false, &row});
        }
    }
    s_list.preservePosition();
    s_list.init(tr("core.lang_download"), s_items.data(), static_cast<uint16_t>(s_items.size()));
    s_list.markDirty();
}

/// Takes the result of the catalog job the list started. \return true once it ended.
bool takeLoadResult()
{
    if (!s_loading || LanguageDownload::instance().busy()) return false;
    s_loading = false;
    s_loadError = LanguageDownload::instance().error();
    return true;
}

void LangListView::onResume()
{
    takeLoadResult();
    rebuildList();
    ListView::onResume();
}

void LangListView::onTick(uint32_t nowMs)
{
    ListView::onTick(nowMs);
    if (takeLoadResult()) rebuildList();
}

void runLoad(bool connected)
{
    const LanguageDownload::Error err =
        connected ? LanguageDownload::instance().startCatalog() : LanguageDownload::Error::NoWifi;
    s_loading = err == LanguageDownload::Error::None;
    s_loadError = err;
    rebuildList();
}

void startLoad()
{
    shop::withWifi(&runLoad);
}

/// Status line of the install job.
std::string progressStatus()
{
    auto& job = LanguageDownload::instance();
    char buf[64];
    switch (job.phase()) {
        case LanguageDownload::Phase::Catalog:
            return tr("core.shop_loading");
        case LanguageDownload::Phase::Download:
        case LanguageDownload::Phase::Confirm:
            std::snprintf(buf, sizeof(buf), "%s: %u / %u KB", tr("core.shop_downloading"),
                          static_cast<unsigned>(job.fileReceived() / kBytesPerKb),
                          static_cast<unsigned>(job.fileSize() / kBytesPerKb));
            return buf;
        case LanguageDownload::Phase::Done:
            return tr("core.shop_installed");
        case LanguageDownload::Phase::Failed: {
            std::string text = std::string(tr("core.failed")) + ": " + shop::errorText(job.error());
            if (!job.errorDetail().empty()) text += "\n" + job.errorDetail();
            return text;
        }
        case LanguageDownload::Phase::Idle:
            break;
    }
    return std::string();
}

/// Redraws the progress page when its text changed.
void updateProgress()
{
    std::string text = s_jobRow.name + " (" + s_jobRow.code + ")\n\n" + progressStatus();
    if (text == s_progressText) return;
    s_progressText = std::move(text);
    s_progress.init(tr("core.lang_download"), s_progressText.c_str());
    if (cdc::ui::ViewStack::instance().current() == &s_progress) cdc::ui::ViewStack::instance().render();
}

void LangProgressView::onTick(uint32_t nowMs)
{
    InfoView::onTick(nowMs);
    updateProgress();
}

/// Row whose install waits for WiFi.
LangRow s_pendingRow;

void runInstall(bool connected)
{
    const LanguageDownload::Error err =
        connected ? LanguageDownload::instance().startInstall(s_pendingRow.code, s_activate)
                  : LanguageDownload::Error::NoWifi;
    if (err != LanguageDownload::Error::None) {
        cdc::ui::showToastError(shop::errorText(err));
        return;
    }
    s_jobRow = s_pendingRow;
    s_progressText.clear();
    updateProgress();
    cdc::ui::ViewStack::instance().push(&s_progress);
}

void onSelect(uint16_t index, void* userData)
{
    if (index == 0) {
        shop::showSourceMenu(LanguageDownload::instance().source(), kSourceTexts, &startLoad);
        return;
    }
    if (!userData) {
        if (!s_loading) startLoad();
        return;
    }
    s_pendingRow = *static_cast<const LangRow*>(userData);
    shop::withWifi(&runInstall);
}

}  // namespace

void showLanguageDownload(bool activate)
{
    s_activate = activate;
    s_list.setOnSelect(&onSelect);
    s_list.setHint(tr("core.hint_open_back"));
    rebuildList();
    cdc::ui::ViewStack::instance().push(&s_list);
    // Opens the WiFi setup over the list when no network is stored.
    if (!LanguageDownload::instance().busy()) startLoad();
}

}  // namespace cdc::plugin_manager
