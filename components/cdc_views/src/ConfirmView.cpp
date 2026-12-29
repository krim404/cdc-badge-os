/**
 * ConfirmView Implementation
 *
 * Y/N confirmation dialog
 */

#include "cdc_views/ConfirmView.h"
#include "cdc_views/KeyCodes.h"
#include "cdc_views/RenderHelpers.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_hal/IDisplay.h"
#include "esp_timer.h"
#include <goodisplay/gdey029T94.h>
#include <algorithm>
#include <cstring>

namespace cdc::ui {

/**
 * \brief Initializes confirm dialog message and icon.
 * \param message Dialog message text.
 * \param icon Icon type to display in the dialog.
 * \return void
 */
void ConfirmView::init(const char* message, Icon icon) {
    hintKey_ = DEFAULT_HINT_KEY;
    if (message) {
        strncpy(message_, message, MAX_MSG_LEN - 1);
        message_[MAX_MSG_LEN - 1] = '\0';
    } else {
        message_[0] = '\0';
    }
    icon_ = icon;
    acceptFromUs_ = 0;
    dirty_ = true;
}

bool ConfirmView::showPrompt() {
    if (!ViewStack::instance().showModalPrompt(this)) return false;
    acceptFromUs_ = esp_timer_get_time() + PROMPT_MIN_SHOWN_MS * 1000LL;
    return true;
}

/**
 * \brief Cancels like N: hides the dialog, then runs the cancel callback.
 * \return Input handling result for the view stack.
 */
InputResult ConfirmView::onCancel() {
    return onKey(KEY_NO);
}

/**
 * \brief Handles key input for the confirmation dialog.
 * \param key Pressed key code.
 * \return Input handling result for the view stack.
 */
InputResult ConfirmView::onKey(char key) {
    if (key == KEY_YES) {
        if (esp_timer_get_time() < acceptFromUs_) return InputResult::CONSUMED;
        ViewStack::instance().removeModal(this);
        if (onConfirm_) {
            onConfirm_(confirmUserData_);
        }
        return InputResult::CONSUMED;
    }

    if (key == KEY_NO) {
        ViewStack::instance().removeModal(this);
        if (onCancel_) {
            onCancel_(cancelUserData_);
        }
        return InputResult::CONSUMED;
    }

    return InputResult::IGNORED;
}

/**
 * \brief Returns the footer hint for the Y/N keys.
 * \return Localized hint text.
 */
const char* ConfirmView::getFooterHint() const {
    return ui::tr(hintKey_);
}

/**
 * \brief Renders the confirmation dialog.
 * \param partial Indicates partial/full redraw mode.
 * \return void
 */
void ConfirmView::render(bool partial) {
    (void)partial;

    hal::IDisplay* display = hal::getDisplayInstance();
    if (!display) return;

    auto* gfx = static_cast<Gdey029T94*>(display->getNativeHandle());
    if (!gfx) return;

    const uint16_t width = display->getWidth();
    const uint16_t height = display->getHeight();

    int boxX = (width - BOX_WIDTH) / 2;

    // Text position (adjusted if icon present)
    int textX = boxX + 15;
    if (icon_ != Icon::NONE) {
        textX = boxX + 40;  // Shift text right when icon present
    }
    const int maxLineWidth = BOX_WIDTH - (textX - boxX) - TEXT_MARGIN;

    // The box grows with the wrapped message up to the panel height
    const int maxLines = (height - TEXT_TOP - HINT_AREA_HEIGHT) / LINE_HEIGHT;
    const int lines = std::min(render::drawWrapped(nullptr, message_, textX, 0, maxLineWidth, LINE_HEIGHT, maxLines), maxLines);
    const int boxHeight = std::max(BOX_HEIGHT, TEXT_TOP + lines * LINE_HEIGHT + HINT_AREA_HEIGHT);
    int boxY = (height - boxHeight) / 2;

    // Draw white box with double black border
    render::drawDialogFrame(gfx, boxX, boxY, BOX_WIDTH, boxHeight);

    gfx->setTextColor(EPD_BLACK);
    gfx->setTextSize(1);
    gfx->setFont(nullptr);

    // Draw icon if present
    if (icon_ != Icon::NONE) {
        int iconX = boxX + 20;
        int iconY = boxY + 22;

        switch (icon_) {
            case Icon::QUESTION:
                // Question mark in circle
                gfx->drawCircle(iconX, iconY, 8, EPD_BLACK);
                // Classic 5x7 font: the cursor is the glyph's top-left corner
                gfx->setCursor(iconX - 2, iconY - 3);
                gfx->print("?");
                break;

            case Icon::WARNING:
                // Warning triangle
                gfx->drawTriangle(iconX, iconY - 7, iconX - 7, iconY + 6, iconX + 7, iconY + 6, EPD_BLACK);
                gfx->fillRect(iconX - 1, iconY - 2, 2, 5, EPD_BLACK);
                gfx->fillRect(iconX - 1, iconY + 4, 2, 2, EPD_BLACK);
                break;

            case Icon::ERROR:
                // X in circle
                gfx->drawCircle(iconX, iconY, 8, EPD_BLACK);
                gfx->drawLine(iconX - 4, iconY - 4, iconX + 4, iconY + 4, EPD_BLACK);
                gfx->drawLine(iconX - 4, iconY + 4, iconX + 4, iconY - 4, EPD_BLACK);
                break;

            default:
                break;
        }
    }

    render::drawWrapped(gfx, message_, textX, boxY + TEXT_TOP, maxLineWidth, LINE_HEIGHT, maxLines);

    // The key hint shows only while no modal lies above the dialog: the keys
    // go to that modal.
    const IView* topModal = ViewStack::instance().getModal();
    if (!topModal || topModal == this) {
        const char* hint = getFooterHint();
        const int hintMaxWidth = BOX_WIDTH - 2 * TEXT_MARGIN;
        const int hintWidth = std::min(static_cast<int>(std::strlen(hint)) * BUILTIN_GLYPH_W, hintMaxWidth);
        gfx->setCursor(boxX + BOX_WIDTH / 2 - hintWidth / 2, boxY + boxHeight - HINT_BOTTOM);
        render::printTruncated(gfx, hint, hintMaxWidth);
    }

    dirty_ = false;
}

/**
 * \brief Convenience helper functions.
 */

static ConfirmView s_sharedConfirm;

/**
 * \brief Shows a shared modal confirmation dialog instance.
 * \param message Dialog message text.
 * \param onConfirm Callback for confirmation action.
 * \param onCancel Callback for cancel action.
 * \param icon Icon type to display.
 * \param userData User context passed to callbacks.
 * \return void
 */
void showConfirm(const char* message,
                 ConfirmView::ConfirmCallback onConfirm,
                 ConfirmView::CancelCallback onCancel,
                 ConfirmView::Icon icon,
                 void* userData) {
    s_sharedConfirm.init(message, icon);
    s_sharedConfirm.setOnConfirm(onConfirm, userData);
    s_sharedConfirm.setOnCancel(onCancel, userData);
    ViewStack::instance().showModal(&s_sharedConfirm);
    ViewStack::instance().render();
}

} // namespace cdc::ui
