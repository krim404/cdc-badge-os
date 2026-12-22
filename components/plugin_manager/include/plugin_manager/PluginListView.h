/**
 * \file PluginListView.h
 * \brief Main-menu entry "Plugins" - lists all installed WASM plugins.
 *
 * Y starts the highlighted plugin (delegated to PluginManager::startPlugin).
 * A new or changed plugin first shows its permission page; Y there confirms
 * the plugin files as they are and starts it, N returns to the list.
 * 3 opens a context menu with Start/Stop and Enable/Disable actions.
 * N pops back to the previous menu.
 *
 * Each row shows the plugin icon (PluginManifest::iconBitmap()). A
 * background-running plugin is marked with a sun glyph. A disabled plugin is
 * marked with a crossed-out error glyph and cannot be started. Each row has
 * the menu action id "plugin:<id>" (MenuActions.h), so the pick mode of the
 * lists can pick it. The last row, "Download plugins", opens the plugin shop
 * (PluginShopView.h).
 */

#pragma once

#include "cdc_ui/IView.h"
#include "cdc_views/ListView.h"
#include "plugin_manager/PluginManifest.h"

#include <array>
#include <string>
#include <vector>

namespace cdc::plugin_manager {

/**
 * \brief Starts plugin \p id as the plugin list does: a new or changed plugin
 *        first gets its permission page; a failed start shows its reason.
 */
void startPluginWithConfirmation(const std::string& id);

/**
 * \brief Writes the 16x16 icon of a plugin to \p out (cdc::ui::ICON_BYTES):
 *        its own bitmap, else its built-in icon, else the built-in plugin icon.
 * \param mf Manifest of the plugin, nullptr for the built-in plugin icon.
 */
void pluginIconBitmap(const PluginManifest* mf, uint8_t* out);

class PluginListView : public cdc::ui::ViewBase {
public:
    PluginListView();

    void onEnter(void* context = nullptr) override;
    void onExit() override;
    void onResume() override;
    void onPause() override;
    void onListNavChanged() override { list_.onListNavChanged(); }
    void render(bool partial) override;
    bool needsRender() const override { return list_.needsRender(); }
    void markDirty()         override { list_.markDirty(); }
    void clearDirty()        override { list_.clearDirty(); }
    cdc::ui::InputResult onKey(char key) override;
    cdc::ui::InputResult onKeyboard(const cdc::ui::KeyboardEvent& ev) override;
    cdc::ui::InputResult onLongPress(char key) override;
    cdc::ui::InputResult onCancel() override { return list_.onCancel(); }
    /// Rebuilds the rows once a plugin changed its count.
    void onTick(uint32_t nowMs) override;
    const char* getName() const override { return "PluginListView"; }
    const char* getFooterHint() const override;
    void describe(cdc::ui::IDescribeSink& sink, cdc::ui::DescribeDetail detail) const override;
    bool capturesText() const override { return false; }

    /// Rebuild the item list from installed plugins and request a redraw; the
    /// selection stays on the same plugin, or the same row when it is gone.
    /// Called after a context-menu Stop changes a plugin's running state.
    void refresh();

private:
    /// Rebuild the items; `keepSelection` keeps the selected plugin (or the
    /// shop row) selected, else the first row is.
    void rebuildItems(bool keepSelection);
    static void onSelectStatic(uint16_t index, void* userData);
    static void onMenuStatic(uint16_t index, void* userData);
    void onSelect(uint16_t index);
    void onMenu(uint16_t index);

    cdc::ui::ListView list_;
    std::vector<std::string> ids_;
    std::vector<std::string> labels_;
    std::vector<std::string> actionIds_;
    std::vector<std::array<uint8_t, cdc::ui::ICON_BYTES>> icons_;
    std::vector<cdc::ui::ListItem> items_;
    uint32_t countsGeneration_ = 0;
};

}  // namespace cdc::plugin_manager
