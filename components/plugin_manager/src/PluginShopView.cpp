#include "plugin_manager/PluginShopView.h"
#include "plugin_manager/PluginInfoView.h"
#include "plugin_manager/CapabilityChecker.h"
#include "plugin_manager/PluginManager.h"
#include "plugin_manager/PluginShop.h"
#include "ShopUi.h"
#include "plugin_manager/host_api.h"
#include "cdc_core/Cp437.h"
#include "cdc_ui/AltText.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_views/InfoView.h"
#include "cdc_views/ListView.h"
#include "cdc_views/RenderHelpers.h"
#include "cdc_views/ToastView.h"

#include <goodisplay/gdey029T94.h>

#include <cstdio>
#include <string>
#include <vector>

namespace cdc::plugin_manager {

namespace {

using cdc::ui::tr;

constexpr uint32_t kBytesPerKb = 1024;
/// Texts of the shop source menu.
const shop::SourceTexts kSourceTexts{"core.shop_source", "core.shop_change", "core.shop_default",
                                     "core.shop_source_prompt", "core.shop_err_source",
                                     "core.shop_source_warning"};
/// Glyph before the version of a plugin with a newer catalog version.
constexpr char kUpdateMark = static_cast<char>(UI_ICON_ARROW_UP);
/// Row layout: text inset, line tops of the two text lines, gap before the version.
constexpr int kRowTextX = 4;
constexpr int kRowLine1Y = 1;
constexpr int kRowLine2Y = 9;
constexpr int kRowVersionGap = 6;
/// Bytes of the "Needs firmware with API x.y.z" text.
constexpr size_t kNeedsApiBytes = 64;

/// One plugin row; texts in CP437.
struct ShopRow {
    std::string id;
    std::string name;
    std::string description;
    std::string version;  ///< Catalog version, with its install mark.
    std::string installed;  ///< Installed version, empty if none.
    const char* alt = nullptr;  ///< Speech output text of the install mark, nullptr for none.
    /// "Needs firmware with API x.y.z" while this firmware cannot run the plugin, else empty.
    std::string needsApi;
    uint32_t wasmSize = 0;
};

/// Rows with a ShopRow draw name and version on the first line and the description below.
bool renderShopRow(Gdey029T94* gfx, const cdc::ui::ListItem& item, uint16_t, int x, int y, int w,
                   int, bool, void*)
{
    if (!gfx || !item.userData) return false;
    const auto* row = static_cast<const ShopRow*>(item.userData);
    int16_t bx = 0;
    int16_t by = 0;
    uint16_t vw = 0;
    uint16_t vh = 0;
    gfx->getTextBounds(row->version.c_str(), 0, 0, &bx, &by, &vw, &vh);
    const int right = x + w - kRowTextX;
    gfx->setCursor(x + kRowTextX, y + kRowLine1Y);
    cdc::ui::render::printTruncated(gfx, row->name.c_str(), right - vw - kRowVersionGap - (x + kRowTextX));
    gfx->setCursor(right - vw, y + kRowLine1Y);
    cdc::ui::render::printText(gfx, row->version.c_str());
    gfx->setCursor(x + kRowTextX, y + kRowLine2Y);
    cdc::ui::render::printTruncated(gfx, row->description.c_str(), right - (x + kRowTextX));
    return true;
}

class ShopListView : public cdc::ui::ListView {
public:
    void onResume() override;
    void onTick(uint32_t nowMs) override;
    const char* getName() const override { return "PluginShopView"; }
};

class ShopProgressView : public cdc::ui::InfoView {
public:
    void onTick(uint32_t nowMs) override;
    void onExit() override;
    const char* getName() const override { return "PluginShopProgress"; }
};

ShopListView s_list;
ShopProgressView s_progress;
PluginInfoView s_permView;

std::vector<ShopRow> s_rows;
std::vector<cdc::ui::ListItem> s_items;
std::string s_sourceLabel;
std::string s_statusLabel;
std::string s_progressText;

bool s_loading = false;  ///< The list started the running catalog job.
PluginShop::Error s_loadError = PluginShop::Error::None;
ShopRow s_jobRow;        ///< Plugin of the install job the progress page follows.
bool s_permShown = false;

void startLoad();

/// Rebuilds the plugin rows from the catalog; only while no job runs.
void rebuildRows()
{
    auto& shop = PluginShop::instance();
    if (shop.busy()) return;
    s_rows.clear();
    if (s_loadError != PluginShop::Error::None) return;
    auto& mgr = PluginManager::instance();
    for (const auto& e : shop.catalog()) {
        ShopRow row;
        row.id = e.id;
        row.name = cdc::core::cp437::fromUtf8(e.name.c_str());
        row.description = cdc::core::cp437::fromUtf8(e.description.c_str());
        row.wasmSize = e.file(shop::FileKind::Wasm).size;
        const auto mf = mgr.getManifest(e.id);
        if (mf) row.installed = mf->version;
        const shop::InstallState state =
            shop::installState(mf ? mf->version.c_str() : nullptr, e.version.c_str());
        if (!hostApiLevelSupported(e.apiLevel)) {
            char text[kNeedsApiBytes];
            std::snprintf(text, sizeof(text), tr("core.shop_needs_api"), hostApiLevelText(e.apiLevel).c_str());
            row.needsApi = text;
            row.version += static_cast<char>(cdc::ui::GLYPH_WARNING);
        } else if (state == shop::InstallState::Installed) {
            row.version += static_cast<char>(cdc::ui::GLYPH_INSTALLED);
            row.alt = cdc::ui::glyphAlt(cdc::ui::GLYPH_INSTALLED);
        } else if (state == shop::InstallState::UpdateAvailable) {
            row.version += kUpdateMark;
            row.alt = tr("core.a11y_alt_update");
        }
        row.version += cdc::core::cp437::fromUtf8(e.version.c_str());
        s_rows.push_back(std::move(row));
    }
}

/// Rebuilds the list: the source row, then the plugins or one status row.
void rebuildList()
{
    auto& shop = PluginShop::instance();
    rebuildRows();
    s_sourceLabel = shop::sourceLabel(shop.source(), kSourceTexts);
    s_items.clear();
    s_items.push_back(cdc::ui::ListItem{s_sourceLabel.c_str()});
    if (s_loading) {
        s_statusLabel = tr("core.shop_loading");
    } else if (s_loadError != PluginShop::Error::None) {
        s_statusLabel = shop::errorText(s_loadError);
    } else {
        s_statusLabel = tr("core.shop_empty");
    }
    if (s_loading || s_rows.empty()) {
        s_items.push_back(cdc::ui::ListItem{s_statusLabel.c_str()});
    } else {
        for (auto& row : s_rows) {
            s_items.push_back(cdc::ui::ListItem{row.name.c_str(), 0, false, &row});
            s_items.back().alt = row.needsApi.empty() ? row.alt : row.needsApi.c_str();
        }
    }
    s_list.preservePosition();
    s_list.init(tr("core.shop_title"), s_items.data(), static_cast<uint16_t>(s_items.size()));
    s_list.markDirty();
}

/// Takes the result of the catalog job the list started. \return true once it ended.
bool takeLoadResult()
{
    if (!s_loading || PluginShop::instance().busy()) return false;
    s_loading = false;
    s_loadError = PluginShop::instance().error();
    return true;
}

void ShopListView::onResume()
{
    takeLoadResult();
    rebuildList();
    ListView::onResume();
}

void ShopListView::onTick(uint32_t nowMs)
{
    ListView::onTick(nowMs);
    if (takeLoadResult()) rebuildList();
}

void runLoad(bool connected)
{
    const PluginShop::Error err =
        connected ? PluginShop::instance().startCatalog() : PluginShop::Error::NoWifi;
    s_loading = err == PluginShop::Error::None;
    s_loadError = err;
    rebuildList();
}

void startLoad()
{
    shop::withWifi(&runLoad);
}

/// Permission page Y: continues the install.
void onInstallAllowed(void*)
{
    cdc::ui::ViewStack::instance().pop();
    PluginShop::instance().confirm(true);
}

/// Permission page N: cancels the install.
void onInstallDeclined(void*)
{
    cdc::ui::ViewStack::instance().pop();
    PluginShop::instance().confirm(false);
}

/// Shows the permission page of the staged manifest.
void showPermissionPage()
{
    std::string extra;
    if (!s_jobRow.installed.empty()) {
        extra = std::string(tr("core.shop_installed_version")) + ": " + s_jobRow.installed + "\n\n";
    }
    s_permView.loadForManifest(PluginShop::instance().stagedManifest(),
                               static_cast<long>(s_jobRow.wasmSize), extra);
    s_permView.setYesNoCallbacks(&onInstallAllowed, &onInstallDeclined);
    s_permView.setHint(tr("core.shop_hint_install"));
    cdc::ui::ViewStack::instance().push(&s_permView);
}

/// Status line of the install job.
std::string progressStatus()
{
    auto& shop = PluginShop::instance();
    char buf[64];
    switch (shop.phase()) {
        case PluginShop::Phase::Catalog:
            return tr("core.shop_loading");
        case PluginShop::Phase::Download:
        case PluginShop::Phase::Confirm:
            std::snprintf(buf, sizeof(buf), "%s %s: %u / %u KB", tr("core.shop_downloading"),
                          shop.fileLabel(),
                          static_cast<unsigned>(shop.fileReceived() / kBytesPerKb),
                          static_cast<unsigned>(shop.fileSize() / kBytesPerKb));
            return buf;
        case PluginShop::Phase::Done:
            return tr("core.shop_installed");
        case PluginShop::Phase::Failed: {
            std::string text = std::string(tr("core.failed")) + ": " + shop::errorText(shop.error());
            if (!shop.errorDetail().empty()) text += "\n" + shop.errorDetail();
            return text;
        }
        case PluginShop::Phase::Idle:
            break;
    }
    return std::string();
}

/// Redraws the progress page when its text changed.
void updateProgress()
{
    std::string text = s_jobRow.name + " " + s_jobRow.version + "\n\n" + progressStatus();
    if (text == s_progressText) return;
    s_progressText = std::move(text);
    s_progress.init(tr("core.shop_title"), s_progressText.c_str());
    if (cdc::ui::ViewStack::instance().current() == &s_progress) cdc::ui::ViewStack::instance().render();
}

void ShopProgressView::onTick(uint32_t nowMs)
{
    InfoView::onTick(nowMs);
    updateProgress();
    if (!s_permShown && PluginShop::instance().phase() == PluginShop::Phase::Confirm) {
        s_permShown = true;
        showPermissionPage();
    }
}

void ShopProgressView::onExit()
{
    InfoView::onExit();
    // Leaving before the permission page was answered cancels the install.
    PluginShop::instance().confirm(false);
}

/// Row whose install waits for WiFi.
ShopRow s_pendingRow;

void runInstall(bool connected)
{
    const PluginShop::Error err = connected ? PluginShop::instance().startInstall(s_pendingRow.id)
                                            : PluginShop::Error::NoWifi;
    if (err != PluginShop::Error::None) {
        cdc::ui::showToastError(shop::errorText(err));
        return;
    }
    s_jobRow = s_pendingRow;
    s_permShown = false;
    s_progressText.clear();
    updateProgress();
    cdc::ui::ViewStack::instance().push(&s_progress);
}

/// Starts installing the plugin of \p row, with WiFi brought up on demand, and shows its progress page.
void startInstall(const ShopRow& row)
{
    s_pendingRow = row;
    shop::withWifi(&runInstall);
}

void onSelect(uint16_t index, void* userData)
{
    if (index == 0) {
        shop::showSourceMenu(PluginShop::instance().source(), kSourceTexts, &startLoad);
        return;
    }
    if (!userData) {
        if (!s_loading) startLoad();
        return;
    }
    const auto& row = *static_cast<const ShopRow*>(userData);
    if (!row.needsApi.empty()) {
        cdc::ui::showToastError(row.needsApi.c_str());
        return;
    }
    startInstall(row);
}

}  // namespace

void showPluginShop()
{
    s_list.setOnSelect(&onSelect);
    s_list.setItemRenderer(&renderShopRow);
    s_list.setHint(tr("core.hint_open_back"));
    rebuildList();
    cdc::ui::ViewStack::instance().push(&s_list);
    // Opens the WiFi setup over the list when no network is stored.
    if (!PluginShop::instance().busy()) startLoad();
}

}  // namespace cdc::plugin_manager
