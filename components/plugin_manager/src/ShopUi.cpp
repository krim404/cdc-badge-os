#include "ShopUi.h"
#include "cdc_os_ui/WifiHandlers.h"
#include "cdc_ui/I18n.h"
#include "cdc_views/ContextMenuView.h"
#include "cdc_views/T9InputView.h"
#include "cdc_views/ToastView.h"

#include <cstring>
#include <iterator>

namespace cdc::plugin_manager::shop {

namespace {

using cdc::ui::tr;

/// Scheme every source starts with (isValidSource()); the source row omits it.
constexpr const char* kHttpsPrefix = "https://";

/// Job waiting for cdc::ui::requestWifiConnection().
WifiJob s_wifiJob = nullptr;

/// State of the open source menu.
SourceSetting* s_source = nullptr;
const SourceTexts* s_texts = nullptr;
void (*s_reload)() = nullptr;
cdc::ui::ContextMenuItem s_menuItems[3];

void onWifiReady(cdc::ui::WifiRequestResult result, void* /*userData*/)
{
    const WifiJob job = s_wifiJob;
    s_wifiJob = nullptr;
    const bool connected = result == cdc::ui::WifiRequestResult::CONNECTED;
    if (job) job(connected);
    if (connected) cdc::ui::WifiHandlers::instance().release();
}

void onSourceSaved(const char* text)
{
    if (!s_source->set(text)) {
        cdc::ui::showToastError(tr(s_texts->invalid));
        return;
    }
    s_reload();
    if (s_texts->untrusted && !s_source->isDefault()) {
        cdc::ui::showToastAlertSticky(tr(s_texts->untrusted));
    }
}

void onMenuChange()
{
    cdc::ui::hideContextMenu();
    const std::string current = s_source->get();
    cdc::ui::showT9Input(tr(s_texts->prompt), current.c_str(), &onSourceSaved,
                         static_cast<uint16_t>(kSourceMaxLen));
}

void onMenuDefault()
{
    cdc::ui::hideContextMenu();
    if (!s_source->reset()) {
        cdc::ui::showToastError(tr("core.failed"));
        return;
    }
    s_reload();
}

void onMenuReload()
{
    cdc::ui::hideContextMenu();
    s_reload();
}

}  // namespace

void withWifi(WifiJob job)
{
    if (cdc::ui::WifiHandlers::instance().isConnected()) {
        job(true);
        return;
    }
    s_wifiJob = job;
    cdc::ui::requestWifiConnection(&onWifiReady, nullptr);
}

std::string sourceLabel(const SourceSetting& source, const SourceTexts& texts)
{
    return std::string(tr(texts.title)) + ": " + source.get().substr(std::strlen(kHttpsPrefix));
}

void showSourceMenu(SourceSetting& source, const SourceTexts& texts, void (*reload)())
{
    s_source = &source;
    s_texts = &texts;
    s_reload = reload;
    s_menuItems[0] = cdc::ui::ContextMenuItem{tr(texts.change), &onMenuChange};
    s_menuItems[1] = cdc::ui::ContextMenuItem{tr(texts.reset), &onMenuDefault};
    s_menuItems[2] = cdc::ui::ContextMenuItem{tr("core.shop_reload"), &onMenuReload};
    cdc::ui::showContextMenu(tr(texts.title), s_menuItems, std::size(s_menuItems));
}

}  // namespace cdc::plugin_manager::shop
