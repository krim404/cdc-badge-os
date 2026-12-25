/**
 * \file host_api_ui.cpp
 * \brief Toast, message, info, image and Markdown views, the browser, pop,
 *        repaint, wink, the speech output description and announcements,
 *        the built-in icon names and the plugin count. The views with plugin callbacks (lists, inputs,
 *        canvas, confirm) live in host_api_ui_views.cpp and PluginUiState.
 *
 * Every UI call returns HOST_ERR_BUSY unless the caller is the foreground
 * plugin and the badge is unlocked. The one exception is the toast (and the
 * message, the same notification): a background plugin may show it on the
 * unlocked badge, prefixed with its plugin name. The icon name lookup and the
 * count are no UI and work from any plugin call.
 */

#include "plugin_manager/host_api.h"
#include "plugin_manager/PluginManager.h"
#include "plugin_manager/Plugin.h"
#include "plugin_manager/PluginUiState.h"
#include "plugin_manager/PluginCounts.h"
#include "plugin_manager/PluginDescription.h"
#include "cdc_views/Icons.h"
#include "cdc_core/ModuleRegistry.h"
#include "cdc_hal/IDisplay.h"
#include "cdc_views/ToastView.h"
#include "cdc_views/ImageView.h"
#include "cdc_views/MarkdownView.h"
#include "cdc_views/HtmlViewerHook.h"
#include "cdc_ui/ViewStack.h"
#include "host_markdown.h"
#include "mbedtls/platform_util.h"
#include "host_str_conv.h"
#include "esp_attr.h"

extern "C" void* plg_get_active_plugin(void);

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace {

cdc::ui::ToastView::Icon toIcon(uint8_t v)
{
    switch (v) {
        case UI_ICON_SUCCESS: return cdc::ui::ToastView::Icon::SUCCESS;
        case UI_ICON_ERROR:   return cdc::ui::ToastView::Icon::ERROR;
        case UI_ICON_INFO:    return cdc::ui::ToastView::Icon::INFO;
        case UI_ICON_TASK:    return cdc::ui::ToastView::Icon::TASK;
        case UI_ICON_ALERT:   return cdc::ui::ToastView::Icon::ALERT;
        default:              return cdc::ui::ToastView::Icon::NONE;
    }
}

// One toast shared by all plugin toasts and messages.
cdc::ui::ToastView s_pluginToast;

// Bytes kept of the plugin name that prefixes a background plugin's toast.
constexpr uint32_t kToastNameMax = 24;

// "<plugin name>: <text>" for the calling plugin (callerName()).
std::string withPluginName(const char* text)
{
    char name[kToastNameMax];
    cdc::plugin_manager::callerName(name, sizeof(name));
    return std::string(name) + ": " + text;
}

/// CP437 part of a description read for host_ui_desc_get, wiped after use.
EXT_RAM_BSS_ATTR char s_descPart[cdc::ui::DescriptionRecorder::STRING_CAP];

/// A layer the calling plugin may describe while it is the foreground plugin
/// of the unlocked badge: one of its own views, or the shared image or
/// Markdown viewer shown on its behalf.
bool ownsLayer(const cdc::ui::IView* layer)
{
    if (!cdc::plugin_manager::PluginUiState::callerMayUseUi() || !layer) return false;
    const bool viewer = layer == cdc::ui::sharedImageView() || layer == cdc::ui::sharedMarkdownView();
    return viewer ? layer->isPluginOwned() : cdc::plugin_manager::PluginUiState::instance().ownsView(layer);
}

}  // namespace

extern "C" {

// Takes the plugin toast and every plugin view left on the stack off the
// screen when the badge locks. Runs after the active plugin has stopped.
void plg_ui_on_lock(void)
{
    auto& vs = cdc::ui::ViewStack::instance();
    vs.removeModal(&s_pluginToast);
    for (uint8_t i = vs.depth(); i-- > 1;) {
        cdc::ui::IView* view = vs.at(i);
        if (view && view->isPluginOwned()) vs.remove(view);
    }
}

int host_ui_push_toast(const char* text, uint8_t icon, uint16_t duration_ms)
{
    if (!plg_get_active_plugin() || cdc::core::ModuleRegistry::instance().isLocked()) {
        return HOST_ERR_BUSY;
    }
    if (!text) return HOST_ERR_INVALID_ARG;
    // Only the foreground plugin's toast goes without the plugin name.
    const std::string shown = cdc::plugin_manager::PluginUiState::callerMayUseUi()
                                  ? std::string(text) : withPluginName(text);
    std::string cp = cdc::plugin_manager::toDisplay(shown.c_str());
    // The UI task renders and ticks the toast under the stack mutex.
    cdc::ui::ViewStack::Guard guard(cdc::ui::ViewStack::Guard::WAIT_FOREVER);
    s_pluginToast.init(cp.c_str(), toIcon(icon), duration_ms, true);
    s_pluginToast.setPluginOwned(true);
    char name[kToastNameMax];
    cdc::plugin_manager::callerName(name, sizeof(name));
    cdc::plugin_manager::PluginDescription::instance().nameLayer(&s_pluginToast, name);
    auto& vs = cdc::ui::ViewStack::instance();
    vs.showModal(&s_pluginToast);
    // Refused while a firmware prompt or PIN entry is open.
    if (!vs.isModalShown(&s_pluginToast)) return HOST_ERR_BUSY;
    vs.render();
    return HOST_OK;
}

int host_ui_push_message(const char* text, uint8_t icon, uint32_t duration_ms)
{
    return host_ui_push_toast(text, icon,
                              static_cast<uint16_t>(std::min<uint32_t>(duration_ms, UINT16_MAX)));
}

int host_ui_push_info(const char* title, const char* body)
{
    if (!cdc::plugin_manager::PluginUiState::callerMayUseUi()) return HOST_ERR_BUSY;
    return cdc::plugin_manager::PluginUiState::instance().pushInfo(title, body);
}

int host_ui_view_image(const uint8_t* data, uint32_t len)
{
    if (!cdc::plugin_manager::PluginUiState::callerMayUseUi()) return HOST_ERR_BUSY;
    if (!data || len == 0 || len > cdc::ui::ImageView::MAX_ENCODED_BYTES) {
        return HOST_ERR_INVALID_ARG;
    }
    return cdc::ui::showImage(nullptr, data, len, true) ? HOST_OK : HOST_ERR_BUSY;
}

int host_ui_view_markdown(const uint8_t* data, uint32_t len)
{
    if (!cdc::plugin_manager::PluginUiState::callerMayUseUi()) return HOST_ERR_BUSY;
    if (!data || len == 0) return HOST_ERR_INVALID_ARG;
    // The viewer shows less than MAX_SOURCE bytes; the rest is never copied.
    std::string src(reinterpret_cast<const char*>(data),
                    std::min<uint32_t>(len, cdc::ui::MarkdownView::MAX_SOURCE));
    return cdc::plugin_manager::showPluginMarkdown(nullptr, cdc::plugin_manager::toDisplay(src.c_str()))
               ? HOST_OK : HOST_ERR_BUSY;
}

int host_browser_open(const char* url)
{
    if (!cdc::plugin_manager::PluginUiState::callerMayUseUi()) return HOST_ERR_BUSY;
    if (!url || !url[0]) return HOST_ERR_INVALID_ARG;
    auto* p = static_cast<cdc::plugin_manager::Plugin*>(plg_get_active_plugin());
    if (!p || !p->manifest().capabilities.http) return HOST_ERR_NO_CAPABILITY;
    cdc::ui::UrlOpenerFn opener = cdc::ui::urlOpener();
    if (!opener) return HOST_ERR_NOT_SUPPORTED;  // browser module not present
    opener(url);  // URL stays raw UTF-8 (not display-converted)
    return HOST_OK;
}

int host_ui_pop(void)
{
    if (!cdc::plugin_manager::PluginUiState::callerMayUseUi()) return HOST_ERR_BUSY;
    // A shown modal (toast/confirm/context menu) sits above the view stack, so
    // "go back" dismisses the plugin's modal before its view. Only a layer
    // shown for a plugin goes; a system modal that asks something or a system
    // view stays, and a system notice (feedback toast) is looked through.
    return cdc::ui::ViewStack::instance().popPluginTopLayer() ? HOST_OK : HOST_ERR_BUSY;
}

int host_ui_pop_to_plugin(void)
{
    if (!cdc::plugin_manager::PluginUiState::callerMayUseUi()) return HOST_ERR_BUSY;
    uint8_t base = cdc::plugin_manager::PluginManager::instance().pluginBaseDepth();
    // The plugin's first view sits at base + 1; collapse the plugin's views
    // above it in one step. A system view above them (prompt, PIN entry,
    // confirmation) stays, and so do modals and the views below the plugin.
    cdc::ui::ViewStack::instance().popPluginViewsToDepth(base + 1);
    return HOST_OK;
}

int host_ui_repaint(void)
{
    if (!cdc::plugin_manager::PluginUiState::callerMayUseUi()) return HOST_ERR_BUSY;
    cdc::ui::IView* top = cdc::ui::ViewStack::instance().pluginTopLayer();
    if (!top || !top->isPluginOwned()) return HOST_ERR_NOT_FOUND;
    top->markDirty();
    return HOST_OK;
}

int host_ui_wink(uint8_t count, uint16_t period_ms)
{
    if (!cdc::plugin_manager::PluginUiState::callerMayUseUi()) return HOST_ERR_BUSY;
    cdc::hal::winkBacklight(count ? count : 2, period_ms ? period_ms : 150);
    return HOST_OK;
}

int host_ui_desc_begin(void)
{
    return cdc::plugin_manager::PluginDescription::instance().begin(&ownsLayer);
}

int host_ui_desc_get(uint8_t part, uint16_t index, char* out, uint32_t out_cap)
{
    if (!out || out_cap == 0) return HOST_ERR_INVALID_ARG;
    out[0] = '\0';
    const int n = cdc::plugin_manager::PluginDescription::instance().get(&ownsLayer, part, index, s_descPart,
                                                                         sizeof(s_descPart));
    const int rc = n < 0 ? n
                         : cdc::plugin_manager::copyUtf8(s_descPart, out,
                                                         std::min<uint32_t>(out_cap, HOST_UI_DESC_TEXT_MAX + 1));
    mbedtls_platform_zeroize(s_descPart, sizeof(s_descPart));
    return rc;
}

int host_ui_desc_amend(uint8_t part, uint16_t index, uint8_t op, const char* text, const char* label,
                       uint8_t group)
{
    return cdc::plugin_manager::PluginDescription::instance().amend(&ownsLayer, part, index, op, text, label, group);
}

int host_ui_desc_commit(void)
{
    return cdc::plugin_manager::PluginDescription::instance().commit(&ownsLayer);
}

int host_ui_announce(const char* text)
{
    return cdc::plugin_manager::PluginDescription::instance().announce(&ownsLayer, text,
                                                                       static_cast<uint32_t>(host_uptime_ms()));
}

int host_ui_icon_id(const char* name)
{
    const cdc::ui::IconId id = cdc::ui::iconByName(name);
    return id == cdc::ui::IconId::NONE ? HOST_ERR_NOT_FOUND : static_cast<int>(id);
}

int host_ui_set_count(uint16_t count)
{
    auto* p = static_cast<cdc::plugin_manager::Plugin*>(plg_get_active_plugin());
    if (!p) return HOST_ERR_NOT_FOUND;
    auto& counts = cdc::plugin_manager::PluginCounts::instance();
    if (counts.set(p->id().c_str(), count)) return HOST_OK;
    return counts.get(p->id().c_str()) == count ? HOST_ERR_GENERIC : HOST_ERR_NO_MEMORY;
}

}  // extern "C"
