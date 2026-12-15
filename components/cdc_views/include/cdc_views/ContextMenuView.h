#pragma once

#include "cdc_ui/IView.h"
#include <cstdint>

namespace cdc::ui {

/**
 * Context menu item
 */
struct ContextMenuItem {
    const char* label;
    void (*callback)();
};

/**
 * ContextMenuView - Quick popup menu overlay
 *
 * Shows a popup menu that can be triggered from anywhere, as a modal overlay
 * on top of the current view. It closes itself after 60 s without a key.
 *
 * Keys:
 *   2 / 8      = Up / Down, wrapping around
 *   long 2 / 8 = First / last entry
 *   Y          = Select
 *   N          = Cancel (close menu)
 */
class ContextMenuView : public ViewBase {
public:
    static constexpr uint8_t MAX_ITEMS = 8;
    static constexpr uint8_t VISIBLE_ITEMS = 4;

    /** \brief How the menu box is drawn. */
    enum class Style : uint8_t {
        POPUP,  ///< Centered box, inverted title bar, VISIBLE_ITEMS rows.
        PANEL,  ///< Box 170 px wide at y 26: title, a rule, PANEL_VISIBLE_ITEMS
                ///< compact rows (the context menus of the unlocked screen).
    };
    static constexpr uint8_t PANEL_VISIBLE_ITEMS = 6;

    /**
     * Initialize context menu
     * @param title Menu title
     * @param items Array of menu items
     * @param count Number of items
     * @param style How the box is drawn
     */
    void init(const char* title, const ContextMenuItem* items, uint8_t count, Style style = Style::POPUP);

    /**
     * Get current selection
     */
    uint8_t getSelection() const { return selection_; }

    // IView implementation
    void render(bool partial) override;
    InputResult onKey(char key) override;
    InputResult onLongPress(char key) override;
    void onTick(uint32_t nowMs) override;
    const char* getName() const override { return "ContextMenuView"; }
    const char* getFooterHint() const override { return nullptr; }
#if FEATURE_AGENT_DEBUG
    void describe(core::JsonWriter& w) const override;
#endif

private:
    const char* title_ = nullptr;
    // Items are copied so callers can safely use stack arrays; the i18n
    // strings the labels point to stay valid until the active language changes.
    ContextMenuItem items_[MAX_ITEMS] = {};
    uint8_t itemCount_ = 0;
    uint8_t selection_ = 0;
    uint8_t scrollPos_ = 0;
    Style style_ = Style::POPUP;
    // Uptime (ms) of the last interaction; 0 until the first tick after show.
    // Used for the auto-dismiss inactivity timeout.
    uint32_t lastActivityMs_ = 0;

    void navigate(bool down);
    /** \brief Selects entry \p index and scrolls it into view. */
    void moveTo(uint8_t index);
    void select();
    uint8_t visibleItems() const { return style_ == Style::PANEL ? PANEL_VISIBLE_ITEMS : VISIBLE_ITEMS; }
    /** \brief Draws the PANEL box. */
    void renderPanel(void* gfx, uint16_t screenWidth);
};

// ============================================================================
// Convenience Functions
// ============================================================================

/**
 * Show a context menu as modal overlay.
 * The menu will close after selection or cancel.
 *
 * @param title Menu title
 * @param items Array of menu items
 * @param count Number of items
 * @param style How the box is drawn
 * @return Pointer to the ContextMenuView
 *
 * Example:
 *   static ContextMenuItem items[] = {
 *       {"Copy", []() { doCopy(); }},
 *       {"Paste", []() { doPaste(); }},
 *       {"Delete", []() { doDelete(); }}
 *   };
 *   showContextMenu("Actions", items, 3);
 */
ContextMenuView* showContextMenu(const char* title, const ContextMenuItem* items, uint8_t count,
                                 ContextMenuView::Style style = ContextMenuView::Style::POPUP);

/**
 * Hide the context menu (if visible)
 */
void hideContextMenu();

} // namespace cdc::ui
