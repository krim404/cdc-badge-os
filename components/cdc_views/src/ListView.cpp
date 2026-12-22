/**
 * ListView Implementation
 *
 * Highly reusable scrollable selection menu.
 * Display is 296x128, VISIBLE_ITEMS is fixed at 4.
 */

#include "cdc_views/ListView.h"
#include "cdc_views/CountBubble.h"
#include "cdc_views/Icons.h"
#include "cdc_views/KeyCodes.h"
#include "cdc_views/KeysOnRelease.h"
#include "cdc_views/LayoutConstants.h"
#include "cdc_views/RenderHelpers.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/ListNav.h"
#include "cdc_hal/IDisplay.h"
#include "cdc_core/Raii.h"
#include "cdc_log.h"
#include <goodisplay/gdey029T94.h>

static const char* TAG = "ListView";

/**
 * \brief View-local layout constants for 296x128 panels.
 *
 * Shared SCROLL_INDICATOR_WIDTH comes from cdc::ui::layout in
 * LayoutConstants.h.
 */
static constexpr int TITLE_Y = 5;
static constexpr int LIST_START_Y = 30;
static constexpr int ITEM_PADDING_X = 10;
/// Space between a 16x16 item icon and its label.
static constexpr int ITEM_ICON_GAP = 4;
/// Space around the count bubble at the right end of a row.
static constexpr int ITEM_BUBBLE_MARGIN = 4;
/// Left edge of the number column in list navigation NUMBERS.
static constexpr int NUMBER_X = 4;
using cdc::ui::layout::SCROLL_INDICATOR_WIDTH;

/**
 * \brief Visible item count derived from available list area.
 *
 * Available height: 128 - 30 (header) - 16 (footer) = 82px.
 * With `itemHeight_=18`: 82 / 18 = 4 visible rows.
 */
static constexpr uint8_t VISIBLE_ITEMS = 4;

namespace cdc::ui {

const ListView::PickMode* ListView::pickMode_ = nullptr;

/**
 * \brief Initializes list data and selection state.
 * \param title List title text.
 * \param items Item array pointer.
 * \param count Number of items in `items`.
 * \return void
 */
void ListView::init(const char* title, const ListItem* items, uint16_t count) {
    title_ = title;
    items_ = items;
    itemCount_ = count > MAX_ITEMS ? MAX_ITEMS : count;

    // Only reset position if not preserving (for back-navigation)
    if (!preservePosition_) {
        selection_ = 0;
        scrollPos_ = 0;
        number_.clear();
    } else {
        preservePosition_ = false;
        if (selection_ >= itemCount_) {
            selection_ = itemCount_ > 0 ? itemCount_ - 1 : 0;
        }
        ensureVisible();
    }
    visibleItems_ = VISIBLE_ITEMS;
    dirty_ = true;

    LOG_D(TAG, "init: title='%s', items=%d, visible=%d", title, itemCount_, visibleItems_);
}

/**
 * \brief Sets the selected item index.
 * \param index Target selection index.
 * \return void
 */
void ListView::setSelection(uint16_t index) {
    if (index < itemCount_ && index != selection_) {
        selection_ = index;
        ensureVisible();
        dirty_ = true;
    }
}

/**
 * \brief Returns the currently selected item.
 * \return Pointer to selected item or `nullptr`.
 */
const ListItem* ListView::getSelectedItem() const {
    if (items_ && selection_ < itemCount_) {
        return &items_[selection_];
    }
    return nullptr;
}

/**
 * \brief Navigates the selection up or down.
 * \param down `true` to move down, `false` to move up.
 * \return void
 */
void ListView::navigate(bool down) {
    if (itemCount_ == 0) return;

    if (down) {
        if (selection_ < itemCount_ - 1) {
            selection_++;
        } else {
            // Wrap-around: bottom to top
            selection_ = 0;
            scrollPos_ = 0;
        }
    } else {
        if (selection_ > 0) {
            selection_--;
        } else {
            // Wrap-around: top to bottom
            selection_ = itemCount_ - 1;
        }
    }

    ensureVisible();
    dirty_ = true;

    LOG_D(TAG, "navigate: sel=%d, scroll=%d", selection_, scrollPos_);
}

/**
 * \brief Adjusts scroll position so the selected item is visible.
 * \return void
 */
void ListView::ensureVisible() {
    if (selection_ >= scrollPos_ + visibleItems_) {
        scrollPos_ = selection_ - visibleItems_ + 1;
    }
    if (selection_ < scrollPos_) {
        scrollPos_ = selection_;
    }
}

/**
 * \brief Handles key input for list navigation and actions.
 * \param key Pressed key code.
 * \return Input handling result for the view stack.
 */
InputResult ListView::onKey(char key) {
    if (listNumbers()) {
        const InputResult result = onNumberKey(key);
        if (result != InputResult::IGNORED) return result;
    }
    switch (key) {
        case KEY_UP: {
            cdc::core::RecursiveMutexGuard guard(editMutex_);
            navigate(false);
            return InputResult::CONSUMED;
        }

        case KEY_DOWN: {
            cdc::core::RecursiveMutexGuard guard(editMutex_);
            navigate(true);
            return InputResult::CONSUMED;
        }

        case KEY_YES: { // Select
            // Snapshot the target under the lock; the callback may re-enter the
            // call stack (plugin dispatch) and must not run while editMutex_ is
            // held, so release before invoking it.
            void* userData = nullptr;
            uint16_t sel = 0;
            bool valid = false;
            {
                cdc::core::RecursiveMutexGuard guard(editMutex_);
                if (onSelect_ && items_ && selection_ < itemCount_) {
                    sel = selection_;
                    userData = items_[selection_].userData;
                    valid = true;
                }
            }
            if (valid) {
                onSelect_(sel, userData);
                return InputResult::CONSUMED;
            }
            // No select callback bound: leave KEY_YES free for the plugin
            // (delivered via the KEY_PRESSED EventBus) instead of swallowing it.
            return InputResult::IGNORED;
        }

        case KEY_MENU: // Context menu
            return openMenu();

        case KEY_NO: // Back
            if (pick() && pickMode_->root == this) {
                pickMode_->onCancel();
                return InputResult::CONSUMED;
            }
            return InputResult::REQUEST_POP;

        default:
            return InputResult::IGNORED;
    }
}

InputResult ListView::openMenu() {
    if (!onMenu_) return InputResult::IGNORED;
    void* userData = nullptr;
    uint16_t sel = NO_SELECTION;
    {
        cdc::core::RecursiveMutexGuard guard(editMutex_);
        if (items_ && selection_ < itemCount_) {
            sel = selection_;
            userData = items_[selection_].userData;
        }
    }
    onMenu_(sel, userData);
    return InputResult::CONSUMED;
}

InputResult ListView::onKeyboard(const KeyboardEvent& ev) {
    if (!listNumbers()) return InputResult::IGNORED;
    cdc::core::RecursiveMutexGuard guard(editMutex_);
    if (!number_.onKeyboard(*this, ev)) return InputResult::IGNORED;
    dirty_ = true;
    return InputResult::CONSUMED;
}

/**
 * \brief Digits type the entry number, 0 with none typed pages forward; N
 *        clears a typed number and Y ends it before the entry opens.
 */
InputResult ListView::onNumberKey(char key) {
    if (number_.dismiss()) dirty_ = true;
    if (key >= '0' && key <= '9') {
        cdc::core::RecursiveMutexGuard guard(editMutex_);
        number_.onDigit(*this, key);
        dirty_ = true;
        return InputResult::CONSUMED;
    }
    if ((key == KEY_NO || key == KEY_YES) && number_.active()) {
        number_.clear();
        dirty_ = true;
        if (key == KEY_NO) return InputResult::CONSUMED;
    }
    return InputResult::IGNORED;
}

InputResult ListView::onLongPress(char key) {
    if (listNumbers()) {
        if (number_.dismiss()) dirty_ = true;
        if (key == KEY_MENU) return openMenu();
        cdc::core::RecursiveMutexGuard guard(editMutex_);
        if (number_.onLongPress(*this, key)) {
            dirty_ = true;
            return InputResult::CONSUMED;
        }
    }
    if (key == KEY_YES && pick()) {
        // Copy the item under the lock and call the handler without it, like Y.
        ListItem item{};
        {
            cdc::core::RecursiveMutexGuard guard(editMutex_);
            if (!items_ || selection_ >= itemCount_ || !items_[selection_].id) {
                return InputResult::IGNORED;
            }
            item = items_[selection_];
        }
        pickMode_->onPick(item);
        return InputResult::CONSUMED;
    }
    cdc::core::RecursiveMutexGuard guard(editMutex_);
    if (itemCount_ == 0) return InputResult::IGNORED;
    switch (key) {
        case KEY_UP:   setSelection(0); return InputResult::CONSUMED;
        case KEY_DOWN: setSelection(itemCount_ - 1); return InputResult::CONSUMED;
        default:       return InputResult::IGNORED;
    }
}

const ListView::PickMode* ListView::pick() const {
    return isPluginOwned() ? nullptr : pickMode_;
}

/**
 * \brief In pick mode short presses arrive on release, so that holding Y
 *        yields only its long press (assign) and never also opens the entry;
 *        in list navigation NUMBERS so that holding 0 or 3 yields no digit.
 */
bool ListView::keysOnRelease() const {
    return pick() != nullptr || listNumbers();
}

void ListView::onEnter(void* context) {
    ViewBase::onEnter(context);
    active_ = true;
    setViewKeysOnRelease(keysOnRelease());
}

void ListView::onResume() {
    ViewBase::onResume();
    active_ = true;
    setViewKeysOnRelease(keysOnRelease());
}

void ListView::onPause() {
    ViewBase::onPause();
    active_ = false;
    setViewKeysOnRelease(false);
}

void ListView::onExit() {
    if (pickMode_ && pickMode_->root == this) pickMode_ = nullptr;
    ViewBase::onExit();
    active_ = false;
    setViewKeysOnRelease(false);
}

void ListView::onListNavChanged() {
    if (active_) setViewKeysOnRelease(keysOnRelease());
}

/**
 * \brief Long N leaves one level, as N does: the pick mode on its root list,
 *        else the default cancel.
 */
InputResult ListView::onCancel() {
    if (!pick() || pickMode_->root != this) return ViewBase::onCancel();
    pickMode_->onCancel();
    return InputResult::CONSUMED;
}

/**
 * \brief Returns footer hint text for this list.
 * \return Footer hint string.
 */
const char* ListView::getFooterHint() const {
    const bool numbers = listNumbers();
    if (numbers) {
        if (const char* entry = number_.footer()) return entry;
    }
    if (pick()) {
        return pickMode_->hint;
    }
    if (numbers) {
        return ui::tr(onMenu_ ? "core.hint_numbers_menu" : "core.hint_numbers");
    }
    if (customFooter_) {
        return customFooter_;
    }
    if (customHint_) {
        return customHint_;
    }
    return ui::tr("core.hint_ok_back");
}

/**
 * \brief Renders list rows, selection, scroll indicators, and footer.
 * \param partial Indicates partial/full redraw mode.
 * \return void
 */
void ListView::render(bool partial) {
    hal::IDisplay* display = hal::getDisplayInstance();
    if (!display) return;

    auto* gfx = static_cast<Gdey029T94*>(display->getNativeHandle());
    if (!gfx) return;

    // Serialise against a cross-task writer that may re-point items_ / free the
    // backing buffer mid-render (plugin list edits). No-op when unset.
    cdc::core::RecursiveMutexGuard guard(editMutex_);

    const uint16_t width = display->getWidth();
    const uint16_t height = display->getHeight();

    if (!partial) {
        gfx->fillScreen(EPD_WHITE);
    }

    gfx->setTextWrap(false);  // font/size/color reset centrally in ViewStack::render

    // Title + underline
    render::drawHeaderLeft(gfx, title_, ITEM_PADDING_X, TITLE_Y, width);

    // Items
    const int rowWidth = width - SCROLL_INDICATOR_WIDTH;
    for (uint8_t i = 0; i < visibleItems_; i++) {
        uint16_t itemIndex = scrollPos_ + i;
        int y = LIST_START_Y + i * itemHeight_;
        drawRow(gfx, itemIndex, y, rowWidth);
    }

    // Empty placeholder (after item rects so it's not overpainted)
    if (itemCount_ == 0 && emptyText_) {
        int16_t x1, y1;
        uint16_t w, h;
        gfx->setTextColor(EPD_BLACK);
        gfx->setTextSize(1);
        gfx->getTextBounds(emptyText_, 0, 0, &x1, &y1, &w, &h);
        int x = (width - static_cast<int>(w)) / 2;
        int y = LIST_START_Y + (visibleItems_ * itemHeight_) / 2 - h / 2;
        gfx->setCursor(x < 0 ? 0 : x, y);
        render::printText(gfx, emptyText_);
    }

    // Scroll indicators
    if (itemCount_ > visibleItems_) {
        int indicatorX = width - SCROLL_INDICATOR_WIDTH;
        int listHeight = visibleItems_ * itemHeight_;
        render::drawScrollIndicator(gfx, indicatorX, LIST_START_Y, listHeight,
                                    itemCount_, visibleItems_, scrollPos_);
    }

    // Footer with position counter
    char positionStr[16];
    const char* prefix = nullptr;
    if (itemCount_ > 0) {
        snprintf(positionStr, sizeof(positionStr), "%u/%u  ", selection_ + 1, itemCount_);
        prefix = positionStr;
    }
    const char* hint = getFooterHint();
    render::drawFooterBar(gfx, width, height, prefix, hint, true);

    dirty_ = false;
}

/**
 * \brief Draws one list row (clear, selection background, content).
 * \param gfx Native graphics context.
 * \param itemIndex Absolute item index to draw.
 * \param y Top y coordinate of the row.
 * \param rowWidth Drawable row width (excluding scroll indicator).
 * \return void
 */
void ListView::drawRow(Gdey029T94* gfx, uint16_t itemIndex, int y, int rowWidth) {
    gfx->setFont(nullptr);
    gfx->setTextSize(1);
    gfx->setTextWrap(false);

    // Clear item area
    gfx->fillRect(0, y, rowWidth, itemHeight_, EPD_WHITE);

    if (itemIndex >= itemCount_) return;

    const ListItem& item = items_[itemIndex];
    bool isSelected = (itemIndex == selection_);

    if (isSelected) {
        gfx->fillRect(2, y + 1, rowWidth - 4, itemHeight_ - 2, EPD_BLACK);
        gfx->setTextColor(EPD_WHITE);
    } else {
        gfx->setTextColor(EPD_BLACK);
    }

    int contentX = 0;
    if (listNumbers()) {
        contentX = render::drawEntryNumber(gfx, NUMBER_X, y + 4, itemIndex + 1, itemCount_);
    }

    bool handled = false;
    if (itemRenderer_) {
        handled = itemRenderer_(gfx, item, itemIndex,
                                contentX, y, rowWidth - contentX, itemHeight_,
                                isSelected, itemRendererCtx_);
    }

    if (!handled) {
        int textX = contentX > 0 ? contentX : ITEM_PADDING_X;
        if (item.bitmap) {
            gfx->drawBitmap(textX, y + (itemHeight_ - ICON_SIZE) / 2, item.bitmap, ICON_SIZE, ICON_SIZE,
                            isSelected ? EPD_WHITE : EPD_BLACK);
            textX += ICON_SIZE + ITEM_ICON_GAP;
        }
        if (item.icon) {
            char iconStr[2] = {static_cast<char>(item.icon), '\0'};
            gfx->setCursor(textX, y + 4);
            render::printText(gfx, iconStr);
            if (item.iconDisabled) {
                uint16_t color = isSelected ? EPD_WHITE : EPD_BLACK;
                gfx->drawLine(textX, y + 10, textX + 6, y + 10, color);
            }
            textX += 10;
        } else if (!item.bitmap) {
            uint16_t bullet_color = isSelected ? EPD_WHITE : EPD_BLACK;
            gfx->fillCircle(textX + 2, y + itemHeight_ / 2, 2, bullet_color);
            textX += 9;
        }

        int textRight = rowWidth - 2;
        if (item.count) {
            const int bubbleRight = rowWidth - ITEM_BUBBLE_MARGIN;
            drawCountBubble(gfx, bubbleRight, y + (itemHeight_ - COUNT_BUBBLE_H) / 2, item.count, isSelected);
            textRight = bubbleRight - countBubbleWidth(item.count) - ITEM_BUBBLE_MARGIN;
            gfx->setTextColor(isSelected ? EPD_WHITE : EPD_BLACK);
        }
        gfx->setCursor(textX, y + 4);
        if (item.label) {
            render::printTruncated(gfx, item.label, textRight - textX);
        }
    }
}

/**
 * \brief Marks the list dirty after the caller updated a backing item.
 *
 * Does not touch the panel: a burst of edits within one tick coalesces into a
 * single partial refresh performed by the view-stack render cycle, instead of
 * one e-paper refresh per edit.
 * \param index Item index that changed.
 * \return void
 */
void ListView::updateItem(uint16_t index) {
    cdc::core::RecursiveMutexGuard guard(editMutex_);
    if (!items_ || index >= itemCount_) return;
    markDirty();
}

/**
 * \brief Requests a redraw; the actual repaint happens once per render cycle.
 * \return void
 */
void ListView::repaintPartial() {
    markDirty();
}

/**
 * \brief Reflects a caller-side insertion at `index` and marks dirty.
 * \param index Insertion position (clamped to the current count).
 * \return void
 */
void ListView::insertItem(uint16_t index) {
    cdc::core::RecursiveMutexGuard guard(editMutex_);
    if (!items_ || itemCount_ >= MAX_ITEMS) return;
    if (index > itemCount_) index = itemCount_;
    uint16_t oldCount = itemCount_;
    itemCount_++;
    // Keep the selected item selected: it shifts down when inserting at or
    // before it.
    if (oldCount > 0 && index <= selection_ && selection_ + 1 < itemCount_) {
        selection_++;
    }
    ensureVisible();
    markDirty();
}

/**
 * \brief Reflects a caller-side removal at `index` and marks dirty.
 * \param index Index of the removed item.
 * \return void
 */
void ListView::removeItem(uint16_t index) {
    cdc::core::RecursiveMutexGuard guard(editMutex_);
    if (!items_ || itemCount_ == 0 || index >= itemCount_) return;
    itemCount_--;
    if (selection_ > index) {
        selection_--;
    }
    if (selection_ >= itemCount_) {
        selection_ = itemCount_ > 0 ? itemCount_ - 1 : 0;
    }
    ensureVisible();
    markDirty();
}

/**
 * \brief Convenience factory/helper function.
 */

static ListView s_sharedListView;

/**
 * \brief Shows a shared list view instance with selection callback.
 * \param title List title text.
 * \param items Item array pointer.
 * \param count Number of items.
 * \param onSelect Selection callback.
 * \param hint Optional footer hint override.
 * \return Pointer to the shared `ListView` instance.
 */
ListView* showListView(const char* title, const ListItem* items, uint16_t count,
                       ListView::SelectCallback onSelect, const char* hint) {
    s_sharedListView.init(title, items, count);
    s_sharedListView.setOnSelect(onSelect);
    if (hint) {
        s_sharedListView.setHint(hint);
    }
    ViewStack::instance().push(&s_sharedListView);
    return &s_sharedListView;
}

} // namespace cdc::ui
