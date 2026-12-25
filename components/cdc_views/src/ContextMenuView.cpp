/**
 * ContextMenuView Implementation
 *
 * Quick popup menu displayed as modal overlay.
 */

#include "cdc_views/ContextMenuView.h"
#include "cdc_views/KeyCodes.h"
#include "cdc_views/KeysOnRelease.h"
#include "cdc_views/RenderHelpers.h"
#include "cdc_ui/ListNav.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_hal/IDisplay.h"
#include "cdc_log.h"
#include <goodisplay/gdey029T94.h>
#include <cstring>
#include <algorithm>

static const char* TAG = "ContextMenuView";

/**
 * \brief Layout constants.
 */
static constexpr int BOX_PADDING = 8;
static constexpr int TITLE_HEIGHT = 18;
static constexpr int ITEM_HEIGHT = 16;
static constexpr int MIN_BOX_WIDTH = 120;
static constexpr int MAX_BOX_WIDTH = 200;

/** \brief Auto-dismiss timeout after the last interaction (ms). */
static constexpr uint32_t kMenuTimeoutMs = 60000;

/** \brief Layout of the PANEL style. */
static constexpr int PANEL_W = 170;
static constexpr int PANEL_Y = 26;
static constexpr int PANEL_LINE_H = 11;
static constexpr int PANEL_HEAD_H = 18;
static constexpr int PANEL_BORDER = 2;
static constexpr int PANEL_CLEAR = 2;
static constexpr int PANEL_TITLE_X = 6;
static constexpr int PANEL_TITLE_Y = 4;
static constexpr int PANEL_RULE_Y = 13;
static constexpr int PANEL_RULE_INSET = 4;
static constexpr int PANEL_ITEM_Y = 16;
static constexpr int PANEL_ITEM_X = 8;
static constexpr int PANEL_SEL_INSET = 3;

namespace cdc::ui {

/**
 * \brief Initializes context menu content and selection state.
 * \param title Menu title text.
 * \param items Menu item array.
 * \param count Number of menu items.
 * \param style How the box is drawn.
 * \return void
 */
void ContextMenuView::init(const char* title, const ContextMenuItem* items, uint8_t count, Style style) {
    title_ = title;
    style_ = style;
    itemCount_ = count > MAX_ITEMS ? MAX_ITEMS : count;
    for (uint8_t i = 0; i < itemCount_; i++) {
        items_[i] = items[i];
    }
    selection_ = 0;
    scrollPos_ = 0;
    lastActivityMs_ = 0;
    dirty_ = true;

    LOG_D(TAG, "init: title='%s', items=%d", title ? title : "(null)", itemCount_);
}

/**
 * \brief Moves menu selection up or down with wrap-around.
 * \param down `true` to move down, `false` to move up.
 * \return void
 */
void ContextMenuView::navigate(bool down) {
    if (itemCount_ == 0) return;
    if (down) {
        moveTo(selection_ < itemCount_ - 1 ? selection_ + 1 : 0);
    } else {
        moveTo(selection_ > 0 ? selection_ - 1 : itemCount_ - 1);
    }
    LOG_D(TAG, "navigate: sel=%d, scroll=%d", selection_, scrollPos_);
}

void ContextMenuView::moveTo(uint8_t index) {
    // Restart the inactivity timeout on navigation.
    lastActivityMs_ = 0;
    selection_ = index;
    const uint8_t visible = visibleItems();
    if (selection_ >= scrollPos_ + visible) {
        scrollPos_ = selection_ - visible + 1;
    }
    if (selection_ < scrollPos_) {
        scrollPos_ = selection_;
    }
    dirty_ = true;
}

/**
 * \brief Executes the currently selected context-menu item.
 * \return void
 */
void ContextMenuView::select() {
    if (selection_ < itemCount_) {
        const ContextMenuItem& item = items_[selection_];
        LOG_D(TAG, "select: item='%s'", item.label ? item.label : "(null)");

        // Hide menu first
        ViewStack::instance().removeModal(this);

        // Then call callback
        if (item.callback) {
            item.callback();
        }
    }
}

/**
 * \brief Handles key input for context menu navigation and actions.
 * \param key Pressed key code.
 * \return Input handling result for the view stack.
 */
InputResult ContextMenuView::onKeyboard(const KeyboardEvent& ev) {
    if (!listNumbers() || !number_.onKeyboard(*this, ev)) return InputResult::IGNORED;
    dirty_ = true;
    return InputResult::CONSUMED;
}

InputResult ContextMenuView::onKey(char key) {
    if (listNumbers() && key >= '0' && key <= '9') {
        number_.onDigit(*this, key);
        return InputResult::CONSUMED;
    }
    switch (key) {
        case KEY_UP:
            navigate(false);
            return InputResult::CONSUMED;

        case KEY_DOWN:
            navigate(true);
            return InputResult::CONSUMED;

        case KEY_YES: // Select
            select();
            return InputResult::CONSUMED;

        case KEY_NO: // Cancel
            ViewStack::instance().removeModal(this);
            return InputResult::CONSUMED;

        default:
            return InputResult::IGNORED;
    }
}

/**
 * \brief Long 2 / 8 jump to the first / last entry.
 * \param key Long-pressed key code.
 * \return Input handling result for the view stack.
 */
InputResult ContextMenuView::onLongPress(char key) {
    if (itemCount_ == 0) return InputResult::IGNORED;
    if (listNumbers() && number_.onLongPress(*this, key)) return InputResult::CONSUMED;
    switch (key) {
        case KEY_UP:   moveTo(0); return InputResult::CONSUMED;
        case KEY_DOWN: moveTo(itemCount_ - 1); return InputResult::CONSUMED;
        default:       return InputResult::IGNORED;
    }
}

/**
 * \brief In list navigation NUMBERS short presses arrive on release, so that
 *        holding 0 pages back without paging forward first. The menu uses its
 *        own request bit and leaves the one of the view below untouched.
 */
void ContextMenuView::onEnter(void* context) {
    ViewBase::onEnter(context);
    setViewKeysOnRelease(listNumbers(), hal::IKeypad::DEFER_SRC_MENU);
}

void ContextMenuView::onExit() {
    ViewBase::onExit();
    setViewKeysOnRelease(false, hal::IKeypad::DEFER_SRC_MENU);
}

void ContextMenuView::onListNavChanged() {
    setViewKeysOnRelease(listNumbers(), hal::IKeypad::DEFER_SRC_MENU);
}

/**
 * \brief Auto-dismisses the menu after a period of inactivity.
 * \param nowMs Current uptime in milliseconds.
 * \return void
 */
void ContextMenuView::onTick(uint32_t nowMs) {
    if (lastActivityMs_ == 0) {
        lastActivityMs_ = nowMs;
        return;
    }
    if (nowMs - lastActivityMs_ >= kMenuTimeoutMs) {
        hideContextMenu();
    }
}

/**
 * \brief Renders the context menu popup.
 * \param partial Indicates partial/full redraw mode.
 * \return void
 */
void ContextMenuView::render(bool partial) {
    hal::IDisplay* display = hal::getDisplayInstance();
    if (!display) return;

    auto* gfx = static_cast<Gdey029T94*>(display->getNativeHandle());
    if (!gfx) return;

    const uint16_t screenWidth = display->getWidth();
    const uint16_t screenHeight = display->getHeight();
    if (style_ == Style::PANEL) {
        renderPanel(gfx, screenWidth);
        dirty_ = false;
        return;
    }

    // Calculate box dimensions
    int16_t x1, y1;
    uint16_t maxLabelWidth = 0;

    // Find widest label
    for (uint8_t i = 0; i < itemCount_; i++) {
        if (items_[i].label) {
            uint16_t w, h;
            gfx->getTextBounds(items_[i].label, 0, 0, &x1, &y1, &w, &h);
            if (w > maxLabelWidth) maxLabelWidth = w;
        }
    }

    // Also check title width
    if (title_) {
        uint16_t w, h;
        gfx->getTextBounds(title_, 0, 0, &x1, &y1, &w, &h);
        if (w > maxLabelWidth) maxLabelWidth = w;
    }

    const bool numbers = listNumbers();
    const int numberWidth = numbers ? render::numberColumnWidth(itemCount_) : 0;
    uint16_t boxWidth = maxLabelWidth + numberWidth + BOX_PADDING * 2 + 10;
    if (boxWidth < MIN_BOX_WIDTH) boxWidth = MIN_BOX_WIDTH;
    if (boxWidth > MAX_BOX_WIDTH) boxWidth = MAX_BOX_WIDTH;

    uint8_t visibleCount = std::min(itemCount_, VISIBLE_ITEMS);
    uint16_t boxHeight = TITLE_HEIGHT + (visibleCount * ITEM_HEIGHT) + BOX_PADDING * 2;

    // Center the box
    int boxX = (screenWidth - boxWidth) / 2;
    int boxY = (screenHeight - boxHeight) / 2;

    // Draw box background
    render::drawDialogFrame(gfx, boxX, boxY, boxWidth, boxHeight);

    // Draw title
    gfx->setTextColor(EPD_WHITE);
    gfx->fillRect(boxX + 2, boxY + 2, boxWidth - 4, TITLE_HEIGHT, EPD_BLACK);
    gfx->setCursor(boxX + BOX_PADDING, boxY + 4);
    if (title_) {
        render::printText(gfx, title_);
    }

    // Draw items
    int itemY = boxY + TITLE_HEIGHT + BOX_PADDING;
    for (uint8_t i = 0; i < visibleCount; i++) {
        uint8_t itemIndex = scrollPos_ + i;
        if (itemIndex >= itemCount_) break;

        const ContextMenuItem& item = items_[itemIndex];

        // Clear item area
        gfx->fillRect(boxX + BOX_PADDING - 2, itemY, boxWidth - BOX_PADDING * 2 + 4, ITEM_HEIGHT, EPD_WHITE);

        // Highlight selected
        if (itemIndex == selection_) {
            gfx->fillRect(boxX + BOX_PADDING - 2, itemY, boxWidth - BOX_PADDING * 2 + 4, ITEM_HEIGHT - 1, EPD_BLACK);
            gfx->setTextColor(EPD_WHITE);
        } else {
            gfx->setTextColor(EPD_BLACK);
        }

        int labelX = boxX + BOX_PADDING;
        if (numbers) labelX = render::drawEntryNumber(gfx, labelX, itemY + 2, itemIndex + 1, itemCount_);
        gfx->setCursor(labelX, itemY + 2);
        if (item.label) {
            render::printText(gfx, item.label);
        }

        itemY += ITEM_HEIGHT;
    }

    // Scroll indicators if needed
    if (itemCount_ > VISIBLE_ITEMS) {
        int indicatorX = boxX + boxWidth - BOX_PADDING;
        int indicatorY = boxY + TITLE_HEIGHT + BOX_PADDING;

        // Up arrow
        if (scrollPos_ > 0) {
            gfx->fillTriangle(
                indicatorX, indicatorY + 6,
                indicatorX - 3, indicatorY + 2,
                indicatorX + 3, indicatorY + 2,
                EPD_BLACK
            );
        }

        // Down arrow
        if (scrollPos_ + VISIBLE_ITEMS < itemCount_) {
            int arrowY = boxY + boxHeight - BOX_PADDING - 8;
            gfx->fillTriangle(
                indicatorX, arrowY,
                indicatorX - 3, arrowY + 4,
                indicatorX + 3, arrowY + 4,
                EPD_BLACK
            );
        }
    }

    dirty_ = false;
}

void ContextMenuView::renderPanel(void* gfxPtr, uint16_t screenWidth) {
    auto* gfx = static_cast<Gdey029T94*>(gfxPtr);
    const uint8_t visibleCount = std::min(itemCount_, PANEL_VISIBLE_ITEMS);
    const int h = PANEL_HEAD_H + PANEL_LINE_H * visibleCount;
    const int x0 = (screenWidth - PANEL_W) / 2;
    gfx->fillRect(x0 - PANEL_CLEAR, PANEL_Y - PANEL_CLEAR, PANEL_W + 2 * PANEL_CLEAR, h + 2 * PANEL_CLEAR,
                  EPD_WHITE);
    for (int b = 0; b < PANEL_BORDER; ++b) {
        gfx->drawRect(x0 + b, PANEL_Y + b, PANEL_W - 2 * b, h - 2 * b, EPD_BLACK);
    }
    gfx->setTextColor(EPD_BLACK);
    gfx->setCursor(x0 + PANEL_TITLE_X, PANEL_Y + PANEL_TITLE_Y);
    if (title_) render::printText(gfx, title_);
    gfx->drawFastHLine(x0 + PANEL_RULE_INSET, PANEL_Y + PANEL_RULE_Y, PANEL_W - 2 * PANEL_RULE_INSET, EPD_BLACK);
    for (uint8_t i = 0; i < visibleCount; ++i) {
        const uint8_t itemIndex = scrollPos_ + i;
        if (itemIndex >= itemCount_) break;
        const int y = PANEL_Y + PANEL_ITEM_Y + i * PANEL_LINE_H;
        const bool sel = itemIndex == selection_;
        if (sel) {
            gfx->fillRect(x0 + PANEL_SEL_INSET, y - 1, PANEL_W - 2 * PANEL_SEL_INSET, PANEL_LINE_H - 1, EPD_BLACK);
        }
        gfx->setTextColor(sel ? EPD_WHITE : EPD_BLACK);
        int labelX = x0 + PANEL_ITEM_X;
        if (listNumbers()) labelX = render::drawEntryNumber(gfx, labelX, y, itemIndex + 1, itemCount_);
        gfx->setCursor(labelX, y);
        if (items_[itemIndex].label) render::printText(gfx, items_[itemIndex].label);
    }
}

/**
 * \brief Convenience helper functions.
 */

static ContextMenuView s_sharedContextMenu;

/**
 * \brief Shows the shared context menu instance as modal.
 * \param title Menu title text.
 * \param items Menu item array.
 * \param count Number of menu items.
 * \param style How the box is drawn.
 * \return Pointer to the shared `ContextMenuView` instance.
 */
ContextMenuView* showContextMenu(const char* title, const ContextMenuItem* items, uint8_t count,
                                 ContextMenuView::Style style) {
    s_sharedContextMenu.init(title, items, count, style);
    ViewStack::instance().showModal(&s_sharedContextMenu);
    return &s_sharedContextMenu;
}

/**
 * \brief Hides the shared context menu; other modals stay.
 * \return void
 */
void hideContextMenu() {
    ViewStack::instance().removeModal(&s_sharedContextMenu);
}

} // namespace cdc::ui
