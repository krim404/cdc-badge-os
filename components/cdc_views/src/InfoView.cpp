/**
 * InfoView Implementation
 *
 * Scrollable text display for help screens, about pages, etc.
 */

#include "cdc_views/InfoView.h"
#include "cdc_views/Icons.h"
#include "cdc_views/KeyCodes.h"
#include "cdc_views/LayoutConstants.h"
#include "cdc_views/RenderHelpers.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_ui/I18n.h"
#include "cdc_hal/IDisplay.h"
#include "cdc_log.h"
#include <goodisplay/gdey029T94.h>
#include <cstring>

static const char* TAG = "InfoView";

/**
 * \brief View-local layout constants.
 *
 * Shared values (FOOTER_HEIGHT, SCROLL_INDICATOR_WIDTH) come from
 * cdc::ui::layout in LayoutConstants.h.
 */
static constexpr int TITLE_Y = 5;
static constexpr int TEXT_START_Y = 28;
static constexpr int TEXT_MARGIN = 8;
/// Title icon: top edge (centered on the title text) and space to the title.
static constexpr int TITLE_ICON_Y = 1;
static constexpr int TITLE_ICON_GAP = 4;
using cdc::ui::layout::FOOTER_HEIGHT;
using cdc::ui::layout::SCROLL_INDICATOR_WIDTH;

namespace cdc::ui {

/**
 * \brief Initializes title/text buffers and resets scrolling state.
 * \param title Title text for the info view.
 * \param text Body text content.
 * \return void
 */
namespace {

constexpr uint16_t WRAP_COLS = 44;

/**
 * \brief End of the display line that starts at \p line: its '\n', the last
 *        space before it exceeds WRAP_COLS characters, or the terminator. A
 *        line without such a space runs on past WRAP_COLS.
 */
const char* displayLineEnd(const char* line) {
    const char* lastSpace = nullptr;
    uint16_t col = 0;
    for (const char* p = line; *p && *p != '\n'; ++p, ++col) {
        if (col >= WRAP_COLS && lastSpace) return lastSpace;
        if (*p == ' ') lastSpace = p;
    }
    return line + std::strcspn(line, "\n");
}

/** \brief Start of the display line after the one that ends at \p end (displayLineEnd()). */
const char* nextDisplayLine(const char* end) {
    return *end ? end + 1 : end;
}

}  // namespace

void InfoView::init(const char* title, const char* text) {
    if (title) {
        strncpy(titleBuf_, title, MAX_TITLE_LEN - 1);
        titleBuf_[MAX_TITLE_LEN - 1] = '\0';
    } else {
        titleBuf_[0] = '\0';
    }

    if (!textBuf_) {
        textBuf_ = cdc::core::psramAlloc<char>(MAX_TEXT_LEN);
    }
    if (textBuf_) {
        if (text) {
            strncpy(textBuf_.get(), text, MAX_TEXT_LEN - 1);
            textBuf_.get()[MAX_TEXT_LEN - 1] = '\0';
        } else {
            textBuf_.get()[0] = '\0';
        }
    }

    scrollLine_ = 0;
    totalLines_ = countLines();
    hasTitleIcon_ = false;
    customHint_ = nullptr;
    onYes_ = nullptr;
    onNo_ = nullptr;
    callbackUserData_ = nullptr;
    onMenu_ = nullptr;
    menuUserData_ = nullptr;
    amendSource_ = nullptr;
    amend_ = nullptr;
    amendCtx_ = nullptr;
    dirty_ = true;

    LOG_D(TAG, "init: title='%s', lines=%d", titleBuf_, totalLines_);
}

void InfoView::setTitleIcon(const uint8_t* bitmap) {
    hasTitleIcon_ = bitmap != nullptr;
    if (bitmap) memcpy(titleIcon_, bitmap, ICON_BYTES);
    dirty_ = true;
}

/**
 * \brief Counts newline-separated lines in the current text buffer.
 * \return Number of text lines.
 */
uint16_t InfoView::countLines() const {
    if (!textBuf_ || textBuf_.get()[0] == '\0') return 0;

    uint16_t lines = 1;
    for (const char* end = displayLineEnd(textBuf_.get()); *end; end = displayLineEnd(end + 1)) lines++;
    return lines;
}

/**
 * \brief Scrolls content up or down with wrap-around behavior.
 * \param down `true` to scroll down, `false` to scroll up.
 * \return void
 */
void InfoView::scroll(bool down) {
    if (totalLines_ <= VISIBLE_LINES) return;

    if (down) {
        if (scrollLine_ < totalLines_ - VISIBLE_LINES) {
            scrollLine_++;
        } else {
            // Wrap to top
            scrollLine_ = 0;
        }
    } else {
        if (scrollLine_ > 0) {
            scrollLine_--;
        } else {
            // Wrap to bottom
            scrollLine_ = totalLines_ - VISIBLE_LINES;
        }
    }

    dirty_ = true;
}

/**
 * \brief Cancels like a short N: runs the N callback, or closes the view
 *        without one.
 * \return CONSUMED after the N callback, else REQUEST_POP.
 */
InputResult InfoView::onCancel() {
    if (onNo_) {
        onNo_(callbackUserData_);
        return InputResult::CONSUMED;
    }
    return InputResult::REQUEST_POP;
}

/**
 * \brief Handles key input for scrolling and optional callbacks.
 * \param key Pressed key code.
 * \return Input handling result for the view stack.
 */
InputResult InfoView::onKey(char key) {
    if (key == KEY_YES && onYes_) {
        onYes_(callbackUserData_);
        return InputResult::CONSUMED;
    }
    if (key == KEY_NO && onNo_) {
        onNo_(callbackUserData_);
        return InputResult::CONSUMED;
    }
    if (key == KEY_MENU && onMenu_) {
        onMenu_(menuUserData_);
        return InputResult::CONSUMED;
    }

    switch (key) {
        case KEY_UP:
            scroll(false);
            return InputResult::CONSUMED;

        case KEY_DOWN:
            scroll(true);
            return InputResult::CONSUMED;

        case KEY_NO:  // Back
            return InputResult::REQUEST_POP;

        default:
            // KEY_YES (and any other key) is left free: the plugin can bind it
            // via the KEY_PRESSED EventBus or an explicit onYes_ callback.
            return InputResult::IGNORED;
    }
}

/**
 * \brief Long-press jumps to the first (KEY_UP) or last (KEY_DOWN) page.
 * \param key Pressed key code.
 * \return Input handling result for the view stack.
 */
InputResult InfoView::onLongPress(char key) {
    if (totalLines_ <= VISIBLE_LINES) return InputResult::IGNORED;
    switch (key) {
        case KEY_UP:   scrollLine_ = 0; dirty_ = true; return InputResult::CONSUMED;
        case KEY_DOWN: scrollLine_ = totalLines_ - VISIBLE_LINES; dirty_ = true; return InputResult::CONSUMED;
        default:       return InputResult::IGNORED;
    }
}

/**
 * \brief Returns the footer hint text.
 * \return Footer hint string.
 */
const char* InfoView::getFooterHint() const {
    if (customHint_) {
        return customHint_;
    }
    return ui::tr("core.hint_scroll_back");
}

/**
 * \brief Renders the info view including title, body, scroll indicator, and footer.
 * \param partial Indicates partial/full redraw mode.
 * \return void
 */
void InfoView::render(bool partial) {
    hal::IDisplay* display = hal::getDisplayInstance();
    if (!display) return;

    auto* gfx = static_cast<Gdey029T94*>(display->getNativeHandle());
    if (!gfx) return;

    const uint16_t width = display->getWidth();
    const uint16_t height = display->getHeight();

    if (!partial) {
        gfx->fillScreen(EPD_WHITE);
    } else {
        // Partial repaint (e.g. as a modal over a base view): clear the whole
        // content band including the header, so a header/body underneath does
        // not bleed through behind the freshly drawn title.
        gfx->fillRect(0, 0, width, height - FOOTER_HEIGHT, EPD_WHITE);
    }

    gfx->setFont(nullptr);  // 6x8 built-in (CP437): never inherit a leaked GFX font
    gfx->setTextColor(EPD_BLACK);
    gfx->setTextSize(1);

    // Title + underline
    const char* title = (titleBuf_[0] != '\0') ? titleBuf_ : nullptr;
    int titleX = TEXT_MARGIN;
    if (hasTitleIcon_) {
        gfx->drawBitmap(TEXT_MARGIN, TITLE_ICON_Y, titleIcon_, ICON_SIZE, ICON_SIZE, EPD_BLACK);
        titleX += ICON_SIZE + TITLE_ICON_GAP;
    }
    render::drawHeaderLeft(gfx, title, titleX, TITLE_Y, width);

    // Text area dimensions
    int textAreaWidth = width - TEXT_MARGIN * 2 - SCROLL_INDICATOR_WIDTH;
    int textAreaHeight = height - TEXT_START_Y - FOOTER_HEIGHT;

    // Clear text area
    gfx->fillRect(TEXT_MARGIN, TEXT_START_Y, textAreaWidth, textAreaHeight, EPD_WHITE);

    // Render visible lines
    if (textBuf_ && textBuf_.get()[0] != '\0') {
        const char* lineStart = textBuf_.get();
        uint16_t currentLine = 0;
        int y = TEXT_START_Y;

        // Skip to scroll position
        while (currentLine < scrollLine_ && *lineStart) {
            lineStart = nextDisplayLine(displayLineEnd(lineStart));
            currentLine++;
        }

        // Render visible lines
        for (uint8_t i = 0; i < VISIBLE_LINES && *lineStart; i++) {
            gfx->setCursor(TEXT_MARGIN, y);

            // Print line (character by character to handle no null-terminator)
            const char* lineEnd = displayLineEnd(lineStart);
            while (lineStart < lineEnd) {
                gfx->print(*lineStart);
                lineStart++;
            }
            lineStart = nextDisplayLine(lineEnd);

            y += LINE_HEIGHT;
        }
    }

    // Scroll indicators (if needed)
    if (totalLines_ > VISIBLE_LINES) {
        int indicatorX = width - SCROLL_INDICATOR_WIDTH;
        int listHeight = VISIBLE_LINES * LINE_HEIGHT;
        render::drawScrollIndicator(gfx, indicatorX, TEXT_START_Y, listHeight,
                                    totalLines_, VISIBLE_LINES, scrollLine_);
    }

    // Footer
    char posStr[20];  // Max: "65535-65535/65535  \0"
    const char* prefix = nullptr;
    if (totalLines_ > VISIBLE_LINES) {
        snprintf(posStr, sizeof(posStr), "%u-%u/%u  ",
                 scrollLine_ + 1,
                 scrollLine_ + VISIBLE_LINES > totalLines_ ? totalLines_ : scrollLine_ + VISIBLE_LINES,
                 totalLines_);
        prefix = posStr;
    }
    const char* hint = getFooterHint();
    render::drawFooterBar(gfx, width, height, prefix, hint, true);

    dirty_ = false;
}

/**
 * \brief Convenience factory/helper function.
 */

static InfoView s_sharedInfoView;

/**
 * \brief Shows a shared info view instance and pushes it onto the view stack.
 * \param title Title text.
 * \param text Body text.
 * \param hint Optional custom footer hint.
 * \return Pointer to the shared `InfoView` instance.
 */
InfoView* showInfo(const char* title, const char* text, const char* hint) {
    s_sharedInfoView.init(title, text);
    if (hint) {
        s_sharedInfoView.setHint(hint);
    }
    ViewStack::instance().push(&s_sharedInfoView);
    return &s_sharedInfoView;
}

} // namespace cdc::ui
