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
    if (message) {
        strncpy(message_, message, MAX_MSG_LEN - 1);
        message_[MAX_MSG_LEN - 1] = '\0';
    } else {
        message_[0] = '\0';
    }
    icon_ = icon;
    dirty_ = true;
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
    return ui::tr("core.hint_approve_deny");
}

/**
 * \brief Word-wraps the message into lines of at most \p maxLineWidth pixels.
 *        A word longer than a line is broken at the line width.
 * \param gfx Drawing target, or nullptr to only count lines.
 * \param textX Left edge of the text column.
 * \param textY Top of the first line.
 * \param maxLineWidth Width of the text column in pixels.
 * \param maxLines Number of lines drawn at most; when more text follows, the
 *        last drawn line ends with an ellipsis.
 * \return Number of lines the whole message needs.
 */
int ConfirmView::wrapMessage(Adafruit_GFX* gfx, int textX, int textY, int maxLineWidth, int maxLines) const {
    static constexpr char ELLIPSIS[] = "...";
    char lineBuf[48];
    const int maxLineLen = std::min(maxLineWidth / GLYPH_WIDTH,
                                    static_cast<int>(sizeof(lineBuf) - sizeof(ELLIPSIS)));
    int lineLen = 0;
    int lines = 0;

    auto flushLine = [&](bool more) {
        if (gfx && lines < maxLines) {
            lineBuf[lineLen] = '\0';
            if (more && lines == maxLines - 1) {
                std::strcat(lineBuf, ELLIPSIS);
            }
            gfx->setCursor(textX, textY + lines * LINE_HEIGHT);
            render::printTruncated(gfx, lineBuf, maxLineWidth);
        }
        ++lines;
        lineLen = 0;
    };

    const char* ptr = message_;
    while (*ptr) {
        // Find next word boundary
        const char* wordEnd = ptr;
        while (*wordEnd && *wordEnd != ' ' && *wordEnd != '\n') wordEnd++;

        int wordLen = wordEnd - ptr;

        if (lineLen > 0 && wordLen > 0) {
            if (lineLen + 1 + wordLen > maxLineLen) {
                flushLine(true);
            } else {
                lineBuf[lineLen++] = ' ';
            }
        }
        while (wordLen > 0) {
            const int chunk = std::min(wordLen, maxLineLen - lineLen);
            memcpy(lineBuf + lineLen, ptr, chunk);
            lineLen += chunk;
            ptr += chunk;
            wordLen -= chunk;
            if (wordLen > 0) flushLine(true);
        }

        while (*ptr == ' ') ptr++;
        if (*ptr == '\n') {
            flushLine(ptr[1 + std::strspn(ptr + 1, " ")] != '\0');
            ptr++;
        }
    }

    if (lineLen > 0) flushLine(false);
    return lines;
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
    const int lines = std::min(wrapMessage(nullptr, textX, 0, maxLineWidth, maxLines), maxLines);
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

    wrapMessage(gfx, textX, boxY + TEXT_TOP, maxLineWidth, maxLines);

    // The key hint shows only while no modal lies above the dialog: the keys
    // go to that modal.
    const IView* topModal = ViewStack::instance().getModal();
    if (!topModal || topModal == this) {
        const char* hint = ui::tr("core.hint_approve_deny");
        const int hintMaxWidth = BOX_WIDTH - 2 * TEXT_MARGIN;
        const int hintWidth = std::min(static_cast<int>(std::strlen(hint)) * GLYPH_WIDTH, hintMaxWidth);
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
