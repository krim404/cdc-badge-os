#include "plugin_manager/PluginListView.h"
#include "plugin_manager/PluginCounts.h"
#include "plugin_manager/PluginManager.h"
#include "plugin_manager/PluginInfoView.h"
#include "plugin_manager/PluginShopView.h"
#include "plugin_manager/PluginStorage.h"
#include "plugin_manager/host_api.h"
#include "cdc_views/ToastView.h"
#include "cdc_views/ContextMenuView.h"
#include "cdc_views/ConfirmView.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_os_ui/MenuActions.h"
#include "cdc_log.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace cdc::plugin_manager {

static const char* TAG = "PLG_UI";
static PluginListView* s_active = nullptr;

// Plugin id targeted by the currently-open context menu (key 3). The menu's
// callbacks take no arguments, so the selection is stashed here.
static std::string s_ctxPluginId;
static cdc::ui::ContextMenuItem s_ctxItems[4];

/**
 * \brief Context-menu Stop callback: force-unloads the selected plugin.
 */
static void onCtxStop()
{
    cdc::ui::hideContextMenu();
    if (!s_ctxPluginId.empty()) {
        PluginManager::instance().unloadFromRam(s_ctxPluginId);
    }
    if (s_active) {
        s_active->refresh();
    }
}

/**
 * \brief Context-menu Disable callback: persistently disables and unloads.
 */
static void onCtxDisable()
{
    cdc::ui::hideContextMenu();
    if (!s_ctxPluginId.empty()) {
        (void)PluginManager::instance().setPluginDisabled(s_ctxPluginId, true);  // reports its outcome
    }
    if (s_active) {
        s_active->refresh();
    }
}

/**
 * \brief Context-menu Enable callback: removes the persistent disabled marker.
 */
static void onCtxEnable()
{
    cdc::ui::hideContextMenu();
    if (!s_ctxPluginId.empty()) {
        (void)PluginManager::instance().setPluginDisabled(s_ctxPluginId, false);  // reports its outcome
    }
    if (s_active) {
        s_active->refresh();
    }
}

/**
 * \brief Context-menu callback: switches the start by a scan or a pin.
 */
static void onCtxToggleTrigger()
{
    cdc::ui::hideContextMenu();
    if (s_ctxPluginId.empty()) return;
    const bool enable = !PluginStorage::triggerEnabled(s_ctxPluginId);
    (void)PluginManager::instance().setTriggerEnabled(s_ctxPluginId, enable);  // reports its outcome
}

/// Show a toast describing a non-Ok plugin start result. A result without a
/// named reason carries its numeric code.
static void reportStartResult(StartResult result)
{
    if (result == StartResult::Ok) return;
    LOG_W(TAG, "plugin start result %d", static_cast<int>(result));
    static char msg[96];
    const char* label = nullptr;
    switch (result) {
        case StartResult::PluginAlreadyRunning: label = cdc::ui::tr("core.plugin_err_running"); break;
        case StartResult::ManifestInvalid:      label = cdc::ui::tr("core.plugin_err_manifest"); break;
        case StartResult::CapabilityRejected:   label = cdc::ui::tr("core.plugin_err_caps"); break;
        case StartResult::WamrLoadFailed:       label = cdc::ui::tr("core.plugin_err_wasm_load"); break;
        case StartResult::PluginInitFailed:     label = cdc::ui::tr("core.plugin_err_init"); break;
        case StartResult::PrerequisiteFailed:   label = cdc::ui::tr("core.plugin_err_prereq"); break;
        case StartResult::PluginOnEnterFailed:  label = cdc::ui::tr("core.plugin_err_on_enter"); break;
        case StartResult::Busy:                 label = cdc::ui::tr("core.plugin_err_busy"); break;
        case StartResult::PluginDisabled:
            std::snprintf(msg, sizeof(msg), "%s\n%s", cdc::ui::tr("core.plugin_disabled"),
                          cdc::ui::tr("core.plugin_enable_hint"));
            label = msg;
            break;
        default: break;
    }
    if (!label) {
        std::snprintf(msg, sizeof(msg), "%s\nErr %d", cdc::ui::tr("core.plugin_start_failed"),
                      static_cast<int>(result));
        label = msg;
    }
    cdc::ui::showToastError(label, 3000);
}

// Permission page of a new or changed plugin, and the plugin and fingerprint
// it was built from. Y stores exactly that fingerprint as confirmed.
static PluginInfoView s_permView;
static std::string s_permPluginId;
static PluginStorage::Fingerprint s_permFingerprint;

// Capability ids of the shown plugin that need the second warning, empty for none.
static std::string s_permRisky;

/**
 * \brief Stores the shown plugin files as confirmed and starts the plugin.
 */
static void confirmAndStart(void*)
{
    cdc::ui::ViewStack::instance().ignoreKeysUntilRelease();
    if (!PluginStorage::setConfirmed(s_permPluginId, s_permFingerprint)) {
        cdc::ui::showToastError(cdc::ui::tr("core.plugin_confirm_failed"), 3000);
        return;
    }
    PluginManager::instance().requestIndexRefresh();
    reportStartResult(PluginManager::instance().startPlugin(s_permPluginId));
}

/**
 * \brief Permission page Y: confirms and starts the plugin, after a second
 *        warning when it requests risky capabilities. The confirming key never
 *        reaches the plugin.
 */
static void onPermissionsAllowed(void*)
{
    cdc::ui::ViewStack::instance().ignoreKeysUntilRelease();
    cdc::ui::ViewStack::instance().pop();
    if (s_permRisky.empty()) {
        confirmAndStart(nullptr);
        return;
    }
    static std::string warning;
    warning = std::string(cdc::ui::tr("core.plugin_risk_intro")) + "\n" + capabilityLabels(s_permRisky) +
              "\n" + cdc::ui::tr("core.plugin_risk_trust");
    cdc::ui::showConfirm(warning.c_str(), &confirmAndStart, nullptr,
                         cdc::ui::ConfirmView::Icon::WARNING);
}

/**
 * \brief Permission page N: closes the page without starting the plugin.
 */
static void onPermissionsDeclined(void*)
{
    cdc::ui::ViewStack::instance().pop();
}

/**
 * \brief Starts a plugin; a new or changed plugin first gets its permission page.
 *        The key that started it never reaches the plugin.
 */
void startPluginWithConfirmation(const std::string& id)
{
    cdc::ui::ViewStack::instance().ignoreKeysUntilRelease();
    const StartResult result = PluginManager::instance().startPlugin(id);
    if (result != StartResult::PermissionsUnconfirmed) {
        reportStartResult(result);
        return;
    }
    // The fingerprint covers the bytes the page shows; the start checks it
    // against the bytes it runs.
    PluginManifest mf;
    const auto fp = s_permView.loadForPluginId(id, mf);
    if (!fp) {
        reportStartResult(StartResult::ManifestInvalid);
        return;
    }
    s_permRisky = riskyCapabilityNames(mf.capabilities);
    s_permPluginId = id;
    s_permFingerprint = *fp;
    s_permView.setYesNoCallbacks(&onPermissionsAllowed, &onPermissionsDeclined);
    s_permView.setHint(cdc::ui::tr("core.hint_plugin_confirm"));
    cdc::ui::ViewStack::instance().push(&s_permView);
}

/**
 * \brief Context-menu Start callback: starts the selected (stopped) plugin.
 */
static void onCtxStart()
{
    cdc::ui::hideContextMenu();
    if (!s_ctxPluginId.empty()) {
        startPluginWithConfirmation(s_ctxPluginId);
    }
    if (s_active) {
        s_active->refresh();
    }
}

/**
 * \brief Confirm callback for uninstall: deletes the plugin and refreshes.
 *
 * ConfirmView hides its modal before invoking this, so it only acts.
 */
static void onUninstallConfirmed(void*)
{
    if (!s_ctxPluginId.empty()) {
        (void)PluginManager::instance().uninstallPlugin(s_ctxPluginId);  // reports its outcome
    }
    if (s_active) {
        s_active->refresh();
    }
}

/**
 * \brief Context-menu Uninstall callback: asks for confirmation, then deletes.
 */
static void onCtxUninstall()
{
    cdc::ui::hideContextMenu();
    if (s_ctxPluginId.empty()) return;
    static std::string body;
    body = std::string(cdc::ui::tr("core.uninstall")) + " " + s_ctxPluginId + "?\n"
         + cdc::ui::tr("core.sure");
    cdc::ui::showConfirm(body.c_str(), &onUninstallConfirmed, nullptr,
                         cdc::ui::ConfirmView::Icon::WARNING);
}

void pluginIconBitmap(const PluginManifest* mf, uint8_t* out)
{
    if (mf && mf->has_icon_bitmap) {
        std::memcpy(out, mf->icon_bitmap.data(), cdc::ui::ICON_BYTES);
        return;
    }
    const cdc::ui::IconId id = mf && mf->icon != cdc::ui::IconId::NONE ? mf->icon : cdc::ui::IconId::PLUGIN;
    (void)cdc::ui::iconToBitmap(id, out);  // a parsed manifest holds only valid ids
}

PluginListView::PluginListView() = default;

void PluginListView::onEnter(void* context)
{
    s_active = this;
    list_.setOnSelect(&PluginListView::onSelectStatic);
    list_.setOnMenu  (&PluginListView::onMenuStatic);
    rebuildItems(false);
    list_.onEnter(context);
}

void PluginListView::onExit()
{
    if (s_active == this) s_active = nullptr;
    list_.onExit();
}

void PluginListView::onResume()
{
    s_active = this;
    rebuildItems(true);
    list_.onResume();
}

void PluginListView::onPause()
{
    list_.onPause();
}

void PluginListView::render(bool partial)
{
    list_.render(partial);
}

cdc::ui::InputResult PluginListView::onKey(char key)
{
    return list_.onKey(key);
}

cdc::ui::InputResult PluginListView::onKeyboard(const cdc::ui::KeyboardEvent& ev)
{
    return list_.onKeyboard(ev);
}

cdc::ui::InputResult PluginListView::onLongPress(char key)
{
    return list_.onLongPress(key);
}

const char* PluginListView::getFooterHint() const
{
    return list_.getFooterHint();
}

void PluginListView::describe(cdc::ui::IDescribeSink& sink, cdc::ui::DescribeDetail detail) const
{
    list_.describeList(sink, detail);
    describeKeys(sink, detail);
}

void PluginListView::onTick(uint32_t nowMs)
{
    list_.onTick(nowMs);
    if (PluginCounts::instance().generation() == countsGeneration_) return;
    refresh();
}

void PluginListView::refresh()
{
    rebuildItems(true);
    list_.markDirty();
}

void PluginListView::rebuildItems(bool keepSelection)
{
    // Rows: one per plugin of ids_, then the shop row.
    const uint16_t oldRow = list_.getSelection();
    const bool shopSelected = keepSelection && oldRow == ids_.size();
    const std::string selectedId = keepSelection && oldRow < ids_.size() ? ids_[oldRow] : std::string();

    auto& mgr = PluginManager::instance();
    countsGeneration_ = PluginCounts::instance().generation();
    ids_     = mgr.listInstalledIds();
    labels_.clear();
    actionIds_.clear();
    icons_.clear();
    items_.clear();
    labels_.reserve(ids_.size());
    actionIds_.reserve(ids_.size());
    icons_.reserve(ids_.size());
    items_.reserve(ids_.size() + 1);

    for (const auto& id : ids_) {
        const auto mf = mgr.getManifest(id);
        labels_.push_back(mf ? PluginManager::localizedName(*mf) : id);
        actionIds_.push_back(cdc::ui::PLUGIN_ID_PREFIX + id);
        icons_.emplace_back();
        pluginIconBitmap(mf ? &*mf : nullptr, icons_.back().data());
        // Mark as running for an already-background plugin AND for the active
        // plugin that is about to be demoted to background (the demotion is
        // async, so this would otherwise miss the indicator on first open).
        const bool running = mgr.isRunningInBackground(id) ||
                             (mgr.activePluginIsBackground() && mgr.activePluginId() == id);
        const bool disabled = mgr.isPluginDisabled(id);
        // List icons are drawn as raw CP437 glyphs; 'X' marks a disabled plugin.
        const uint8_t icon = disabled ? static_cast<uint8_t>('X')
                                      : (running ? UI_ICON_SUN : 0);
        const char* alt = disabled ? cdc::ui::tr("core.a11y_alt_disabled")
                                   : (running ? cdc::ui::tr("core.a11y_alt_background") : nullptr);
        items_.push_back(cdc::ui::ListItem{labels_.back().c_str(), icon, false, nullptr,
                                           actionIds_.back().c_str(), icons_.back().data(),
                                           PluginCounts::instance().get(id.c_str()), alt});
    }

    items_.push_back(cdc::ui::ListItem{cdc::ui::tr("core.shop_open"), UI_ICON_ARROW_DOWN});

    if (keepSelection) list_.preservePosition();
    list_.init("Plugins", items_.data(), static_cast<uint16_t>(items_.size()));
    list_.setHint(cdc::ui::tr("core.hint_plugin_list"));
    const auto kept = std::find(ids_.begin(), ids_.end(), selectedId);
    if (shopSelected) {
        list_.setSelection(static_cast<uint16_t>(ids_.size()));
    } else if (kept != ids_.end()) {
        list_.setSelection(static_cast<uint16_t>(kept - ids_.begin()));
    }
}

void PluginListView::onSelectStatic(uint16_t index, void*)
{
    if (s_active) s_active->onSelect(index);
}

void PluginListView::onMenuStatic(uint16_t index, void*)
{
    if (s_active) s_active->onMenu(index);
}

void PluginListView::onSelect(uint16_t index)
{
    if (index == ids_.size()) {
        showPluginShop();
        return;
    }
    if (index > ids_.size()) return;
    const auto& id = ids_[index];
    LOG_I(TAG, "start plugin %s", id.c_str());

    startPluginWithConfirmation(id);
}

void PluginListView::onMenu(uint16_t index)
{
    if (index >= ids_.size()) return;
    s_ctxPluginId = ids_[index];

    auto& mgr = PluginManager::instance();
    const bool running = mgr.isRunningInBackground(s_ctxPluginId) ||
                         (mgr.activePluginIsBackground() && mgr.activePluginId() == s_ctxPluginId);
    const bool disabled = mgr.isPluginDisabled(s_ctxPluginId);

    // A plugin resident in the background (not the one about to be demoted off
    // the foreground) gets a clearer "Stop background" label; both stop via
    // unloadFromRam.
    const bool inBackground = mgr.isRunningInBackground(s_ctxPluginId);

    uint8_t count = 0;
    if (disabled) {
        s_ctxItems[count++] = cdc::ui::ContextMenuItem{cdc::ui::tr("core.enable"), &onCtxEnable};
    } else {
        if (inBackground) {
            s_ctxItems[count++] =
                cdc::ui::ContextMenuItem{cdc::ui::tr("core.plugin_stop_bg"), &onCtxStop};
        } else if (running) {
            s_ctxItems[count++] = cdc::ui::ContextMenuItem{cdc::ui::tr("core.stop"), &onCtxStop};
        } else {
            s_ctxItems[count++] = cdc::ui::ContextMenuItem{cdc::ui::tr("core.start"), &onCtxStart};
        }
        s_ctxItems[count++] = cdc::ui::ContextMenuItem{cdc::ui::tr("core.disable"), &onCtxDisable};
        const auto mf = mgr.getManifest(s_ctxPluginId);
        if (mf && (mf->capabilities.uart_trigger || mf->capabilities.gpio_trigger)) {
            const char* label = PluginStorage::triggerEnabled(s_ctxPluginId) ? "core.plugin_trigger_disable"
                                                                                 : "core.plugin_trigger_enable";
            s_ctxItems[count++] = cdc::ui::ContextMenuItem{cdc::ui::tr(label), &onCtxToggleTrigger};
        }
    }
    s_ctxItems[count++] = cdc::ui::ContextMenuItem{cdc::ui::tr("core.uninstall"), &onCtxUninstall};
    cdc::ui::showContextMenu(cdc::ui::tr("core.actions"), s_ctxItems, count);
}

}  // namespace cdc::plugin_manager
