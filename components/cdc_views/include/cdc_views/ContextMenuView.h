#pragma once

#include "cdc_ui/IView.h"
#include "cdc_views/NumberEntry.h"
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
 *
 * In list navigation NUMBERS (cdc_ui/ListNav.h) every row shows its number
 * and the digits replace 2 / 8: 1-8 select that entry, also held (but 3 and
 * 5), 0 pages forward and long 0 back, both wrapping around.
 */
class ContextMenuView : public ViewBase, private NumberedList {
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
    static_assert(MAX_ITEMS < 10, "a single digit names every entry, so a typed number never waits");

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
    /** \brief In list navigation NUMBERS the arrows of an external keyboard step the selection (NumberEntry). */
    InputResult onKeyboard(const KeyboardEvent& ev) override;
    InputResult onLongPress(char key) override;
    void onEnter(void* context) override;
    void onExit() override;
    void onListNavChanged() override;
    void onTick(uint32_t nowMs) override;
    const char* getName() const override { return "ContextMenuView"; }
    const char* getFooterHint() const override { return nullptr; }
    void describe(IDescribeSink& sink, DescribeDetail detail) const override;
    bool capturesText() const override { return false; }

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
    NumberEntry number_;

    void navigate(bool down);
    /** \brief Selects entry \p index and scrolls it into view. */
    void moveTo(uint8_t index);
    void select();
    uint8_t visibleItems() const { return style_ == Style::PANEL ? PANEL_VISIBLE_ITEMS : VISIBLE_ITEMS; }
    /** \brief Draws the PANEL box. */
    void renderPanel(void* gfx, uint16_t screenWidth);

    // NumberedList
    uint16_t entryCount() const override { return itemCount_; }
    uint16_t selectedEntry() const override { return selection_; }
    void selectEntry(uint16_t index) override { moveTo(static_cast<uint8_t>(index)); }
    uint8_t visibleRows() const override { return visibleItems(); }
    void scrollTo(uint16_t first) override { scrollPos_ = static_cast<uint8_t>(first); }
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
