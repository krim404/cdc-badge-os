/**
 * T9InputView Implementation
 *
 * Multi-tap text input like classic phones.
 */

#include "cdc_views/T9InputView.h"
#include "cdc_views/KeyCodes.h"
#include "cdc_views/RenderHelpers.h"
#include "cdc_views/ToastView.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_ui/I18n.h"
#include "cdc_hal/IDisplay.h"
#include "cdc_core/Cp437.h"
#include "cdc_core/StringUtils.h"
#include "cdc_log.h"
#include "esp_timer.h"
#include "mbedtls/platform_util.h"
#include <goodisplay/gdey029T94.h>
#include <cstring>

static const char* TAG = "T9InputView";

/**
 * \brief T9 digit-to-character mapping table (UTF-8).
 *
 * Order per key: lowercase letters, uppercase letters, digit, then accented
 * variants. Every character has a CP437 glyph in the built-in display font.
 */
static const char* const t9_chars[] = {
    " 0",                                                     // 0
    ".@?!,;:'\"()-_#$%&*+=/\\<>[]{}|^~`1¢£¥¿¡«»½¼±°²µ÷",      // 1
    "abcABC2äáâàåæÄÅÆçÇ",                                     // 2
    "defDEF3éèêëÉ",                                           // 3
    "ghiGHI4íìîï",                                            // 4
    "jklJKL5",                                                // 5
    "mnoMNO6óòôöÖñÑ",                                         // 6
    "pqrsPQRS7ß",                                             // 7
    "tuvTUV8üÜúùû",                                           // 8
    "wxyzWXYZ9ÿ",                                             // 9
};

/// Glyph drawn for a character without a CP437 glyph or a malformed byte.
static constexpr char NO_GLYPH = '?';

/**
 * \brief Byte length of the UTF-8 character at `s`.
 * \param s Start of a character in valid UTF-8.
 * \return Lead byte plus its continuation bytes.
 */
static uint8_t charLen(const char* s) {
    uint8_t n = 1;
    while (cdc::core::isUtf8Continuation(s[n])) n++;
    return n;
}

/**
 * \brief Display layout constants.
 */
static constexpr int TITLE_Y = 5;
static constexpr int TEXT_Y = 50;
static constexpr int TEXT_MARGIN = 10;

namespace cdc::ui {

/**
 * \brief Initializes T9 input state and optional initial text.
 * \param title View title text.
 * \param initialText Initial text value.
 * \param maxLen Maximum input length.
 * \return void
 */
void T9InputView::init(const char* title, const char* initialText, uint16_t maxLen) {
    if (title) {
        strncpy(titleBuf_, title, TITLE_MAX_LEN);
        titleBuf_[TITLE_MAX_LEN] = '\0';
        title_ = titleBuf_;
    } else {
        titleBuf_[0] = '\0';
        title_ = titleBuf_;
    }
    maxLen_ = maxLen > MAX_TEXT_LEN ? MAX_TEXT_LEN : maxLen;

    wipeText();
    if (initialText) {
        len_ = static_cast<uint16_t>(core::utf8PrefixLen(initialText, maxLen_));
        memcpy(text_, initialText, len_);
    }

    // Reset T9 state
    lastKey_ = 0;
    charIndex_ = 0;
    lastPressMs_ = 0;
    cursorActive_ = false;
    onSave_ = nullptr;
    onCancel_ = nullptr;
    hintOverride_ = nullptr;
    placeholder_ = nullptr;
    dirty_ = true;

    LOG_D(TAG, "init: title='%s', maxLen=%d", title ? title : "(null)", maxLen_);
}

/**
 * \brief Wipes the whole text buffer.
 * \return void
 */
void T9InputView::wipeText() {
    mbedtls_platform_zeroize(text_, sizeof(text_));
    len_ = 0;
}

/**
 * \brief Wipes the text when the view is removed.
 * \return void
 */
void T9InputView::onExit() {
    wipeText();
    ViewBase::onExit();
}

/**
 * \brief Returns the character for a key/index in the T9 mapping.
 * \param key Numeric key (`'0'`..`'9'`).
 * \param index Character index within that key map, wrapping around.
 * \return Start of the UTF-8 character inside the mapping table.
 */
const char* T9InputView::getChar(char key, uint8_t index) {
    const char* p = t9_chars[key - '0'];
    for (uint8_t i = index % getCharCount(key); i > 0; i--) {
        p += charLen(p);
    }
    return p;
}

/**
 * \brief Returns the number of mapped characters for a key.
 * \param key Numeric key (`'0'`..`'9'`).
 * \return Number of mapped characters.
 */
uint8_t T9InputView::getCharCount(char key) {
    uint8_t count = 0;
    for (const char* p = t9_chars[key - '0']; *p; p++) {
        if (!core::isUtf8Continuation(*p)) count++;
    }
    return count;
}

/**
 * \brief Returns the byte offset where the last character of the text starts.
 * \return Offset of the last character, or 0 for an empty text.
 */
uint16_t T9InputView::lastCharStart() const {
    uint16_t start = len_;
    while (start > 0) {
        start--;
        if (!core::isUtf8Continuation(text_[start])) break;
    }
    return start;
}

/**
 * \brief Appends one UTF-8 character if it fits within `maxLen_` bytes.
 * \param ch Start of the character.
 * \return `true` if the character was appended.
 */
bool T9InputView::appendChar(const char* ch) {
    const uint8_t n = charLen(ch);
    if (len_ + n > maxLen_) return false;
    memcpy(text_ + len_, ch, n);
    len_ += n;
    text_[len_] = '\0';
    return true;
}

/**
 * \brief Replaces the last character of the text if the replacement fits.
 * \param ch Start of the replacement UTF-8 character.
 * \return `true` if the character was replaced.
 */
bool T9InputView::replaceLastChar(const char* ch) {
    const uint16_t start = lastCharStart();
    const uint8_t n = charLen(ch);
    if (start + n > maxLen_) return false;
    memcpy(text_ + start, ch, n);
    len_ = start + n;
    text_[len_] = '\0';
    return true;
}

/**
 * \brief Processes a numeric key press using multi-tap logic.
 * \param key Numeric key (`'0'`..`'9'`).
 * \return `true` if key was processed, otherwise `false`.
 */
bool T9InputView::processKey(char key) {
    if (key < '0' || key > '9') return false;

    uint32_t now = static_cast<uint32_t>(esp_timer_get_time() / 1000ULL);
    bool sameKey = (key == lastKey_);
    bool timeout = (now - lastPressMs_) > TIMEOUT_MS;

    if (sameKey && !timeout && len_ > 0) {
        // Cycle to the next character of this key that fits in place of the last one
        const uint8_t charCount = getCharCount(key);
        for (uint8_t tries = 0; tries < charCount; tries++) {
            charIndex_ = (charIndex_ + 1) % charCount;
            if (replaceLastChar(getChar(key, charIndex_))) break;
        }
        cursorActive_ = true;
    } else if (appendChar(getChar(key, 0))) {
        // New key or timeout: the previous character stays, the new one is pending
        charIndex_ = 0;
        cursorActive_ = true;
    } else {
        commitCharacter();
        ui::showToastError(ui::tr("core.t9_full"), 800);
        return true;
    }

    lastKey_ = key;
    lastPressMs_ = now;
    dirty_ = true;

    return true;
}

/**
 * \brief Removes the last character from the input buffer.
 * \return void
 */
void T9InputView::backspace() {
    if (len_ > 0) {
        len_ = lastCharStart();
        text_[len_] = '\0';
        lastKey_ = 0;
        cursorActive_ = false;
        dirty_ = true;
    }
}

/**
 * \brief Inserts a numeric digit literally, bypassing multi-tap mapping.
 * \param key Numeric key (`'0'`..`'9'`).
 * \return void
 */
void T9InputView::forceDigit(char key) {
    if (key < '0' || key > '9') return;
    const char digit[] = {key, '\0'};

    // A long-press is always preceded by a short-press of the same key, which
    // already inserted the first T9 multi-tap character for that key. Replace
    // that pending character with the literal digit instead of appending.
    if (lastKey_ == key && len_ > 0) {
        replaceLastChar(digit);
        commitCharacter();
        dirty_ = true;
        return;
    }

    commitCharacter();

    if (appendChar(digit)) {
        dirty_ = true;
    } else {
        ui::showToastError(ui::tr("core.t9_full"), 800);
    }
}

uint16_t T9InputView::appendRaw(const char* text) {
    if (!text) return 0;
    commitCharacter();
    const auto added = static_cast<uint16_t>(core::utf8PrefixLen(text, maxLen_ - len_));
    memcpy(text_ + len_, text, added);
    len_ += added;
    text_[len_] = '\0';
    lastKey_ = 0;
    charIndex_ = 0;
    dirty_ = true;
    return added;
}

/**
 * \brief Commits the currently active multi-tap character.
 * \return void
 */
void T9InputView::commitCharacter() {
    if (lastKey_ != 0) {
        lastKey_ = 0;
        cursorActive_ = false;
        dirty_ = true;
    }
}

/**
 * \brief Handles timeout-based commit for active multi-tap input.
 * \param nowMs Current monotonic time in milliseconds.
 * \return void
 */
void T9InputView::onTick(uint32_t nowMs) {
    (void)nowMs;  // Use own timestamp for consistent timing

    // Check for timeout to commit character
    if (lastKey_ != 0) {
        uint32_t now = static_cast<uint32_t>(esp_timer_get_time() / 1000ULL);
        // Safe comparison: only timeout if now > lastPressMs_ (avoid unsigned wrap)
        if (now >= lastPressMs_ && (now - lastPressMs_) > TIMEOUT_MS) {
            commitCharacter();
        }
    }
}

/**
 * \brief Handles key input for save, backspace, and digit entry.
 * \param key Pressed key code.
 * \return Input handling result for the view stack.
 */
InputResult T9InputView::onKey(char key) {
    switch (key) {
        case KEY_YES:  // Confirm
            commitCharacter();
            if (onSave_) {
                // The callback gets a stack copy: popping wipes text_, and the
                // callback may re-init this view or remove it for good.
                const SaveCallback onSave = onSave_;
                char text[MAX_TEXT_LEN + 1];
                memcpy(text, text_, sizeof(text));
                // Pop ourselves FIRST, then call callback
                // This prevents the callback's pushed view from being popped
                ViewStack::instance().pop();
                onSave(text);
                mbedtls_platform_zeroize(text, sizeof(text));
            }
            return InputResult::CONSUMED;  // Already popped ourselves

        case KEY_NO:  // Backspace
            backspace();
            return InputResult::CONSUMED;

        default:
            if (key >= '0' && key <= '9') {
                processKey(key);
                return InputResult::CONSUMED;
            }
            return InputResult::IGNORED;
    }
}

/**
 * \brief Cancels the input: pops the view first, then notifies the owner, so
 *        a view pushed by the callback stays on the stack.
 * \return CONSUMED: the view has closed itself.
 */
InputResult T9InputView::onCancel() {
    ViewStack::instance().pop();
    if (onCancel_) {
        onCancel_();
    }
    return InputResult::CONSUMED;
}

/**
 * \brief Handles long-press forced digit insertion.
 * \param key Long-pressed key code.
 * \return Input handling result for the view stack.
 */
InputResult T9InputView::onLongPress(char key) {
    if (key >= '0' && key <= '9') {
        // Force insert digit
        forceDigit(key);
        return InputResult::CONSUMED;
    }

    return InputResult::IGNORED;
}

/**
 * \brief Returns localized footer hint text.
 * \return Footer hint string.
 */
const char* T9InputView::getFooterHint() const {
    return hintOverride_ ? hintOverride_ : ui::tr("core.hint_t9_input");
}

/**
 * \brief Renders title, text entry box, cursor state, and footer.
 * \param partial Indicates partial/full redraw mode.
 * \return void
 */
void T9InputView::render(bool partial) {
    hal::IDisplay* display = hal::getDisplayInstance();
    if (!display) return;

    auto* gfx = static_cast<Gdey029T94*>(display->getNativeHandle());
    if (!gfx) return;

    const uint16_t width = display->getWidth();
    const uint16_t height = display->getHeight();

    if (!partial) {
        gfx->fillScreen(EPD_WHITE);
    }

    gfx->setTextColor(EPD_BLACK);
    gfx->setTextSize(1);

    // Title + underline
    render::drawHeaderLeft(gfx, title_, TEXT_MARGIN, TITLE_Y, width);

    // Text input area
    gfx->fillRect(TEXT_MARGIN, TEXT_Y - 5, width - TEXT_MARGIN * 2, 30, EPD_WHITE);
    gfx->drawRect(TEXT_MARGIN - 2, TEXT_Y - 7, width - TEXT_MARGIN * 2 + 4, 34, EPD_BLACK);

    gfx->setCursor(TEXT_MARGIN + 2, TEXT_Y);

    if (len_ == 0 && placeholder_) {
        // Show placeholder when empty
        gfx->setTextColor(EPD_DARKGREY);
        render::printText(gfx, placeholder_);
        gfx->setTextColor(EPD_BLACK);
    } else {
        drawText(gfx, '\0');
    }

    // Footer with hint
    char countStr[16];
    snprintf(countStr, sizeof(countStr), "%u/%u  ", len_, maxLen_);
    const char* hint = getFooterHint();
    render::drawFooterBar(gfx, width, height, countStr, hint, true);

    dirty_ = false;
}

/**
 * \brief Draws the text as CP437 glyphs with the cursor: the pending multi-tap
 *        character inverted, otherwise a bar after the text.
 * \param gfx Display drawing context, cursor at the start of the text.
 * \param mask Glyph drawn for every committed character, or `\\0` for the text itself.
 * \return void
 */
void T9InputView::drawText(Gdey029T94* gfx, char mask) const {
    const uint16_t pending = cursorActive_ ? lastCharStart() : len_;
    for (uint16_t i = 0; i < len_;) {
        uint32_t codepoint = 0;
        const size_t bytes = core::decodeUtf8(text_ + i, &codepoint);
        const uint8_t glyph = bytes ? core::cp437::fromUnicode(codepoint) : 0;
        const char plain = glyph ? static_cast<char>(glyph) : NO_GLYPH;
        if (i == pending) {
            int16_t x = gfx->getCursorX();
            int16_t y = gfx->getCursorY();
            gfx->fillRect(x, y - 2, 8, 14, EPD_BLACK);
            gfx->setTextColor(EPD_WHITE);
            gfx->print(plain);
            gfx->setTextColor(EPD_BLACK);
        } else {
            gfx->print(mask ? mask : plain);
        }
        i += bytes ? bytes : 1;
    }

    if (!cursorActive_) {
        gfx->print("|");
    }
}

/**
 * \brief Convenience factory/helper function.
 */

static T9InputView s_sharedT9Input;

/**
 * \brief Shows a shared T9 input view instance.
 * \param title View title text.
 * \param initialText Initial text value.
 * \param onSave Save callback invoked on confirm.
 * \param maxLen Maximum input length.
 * \return Pointer to the shared `T9InputView` instance.
 */
T9InputView* showT9Input(const char* title, const char* initialText,
                         T9InputView::SaveCallback onSave, uint16_t maxLen) {
    s_sharedT9Input.init(title, initialText, maxLen);
    s_sharedT9Input.setOnSave(onSave);
    ViewStack::instance().push(&s_sharedT9Input);
    return &s_sharedT9Input;
}

} // namespace cdc::ui
