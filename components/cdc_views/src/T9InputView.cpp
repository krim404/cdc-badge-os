/**
 * T9InputView Implementation
 *
 * Multi-tap text input like classic phones.
 */

#include "cdc_views/T9InputView.h"
#include "cdc_views/KeyCodes.h"
#include "cdc_views/LayoutConstants.h"
#include "cdc_views/TextEdit.h"
#include "cdc_ui/KeyboardInput.h"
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
/// Longest UTF-8 encoding of one character in bytes.
static constexpr size_t MAX_UTF8_CHAR_LEN = 4;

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
/// Inner horizontal padding of the text box, both sides together.
static constexpr int TEXT_BOX_PADDING = 4;
/// Advance of one built-in font glyph at text size 1.
static constexpr int GLYPH_WIDTH = 6;
/// Shown in front of the text when its start is scrolled out of the box.
static constexpr char SCROLL_MARKER = '<';

/// Keyboard editor: first text line below the title, line pitch, markers.
static constexpr int EDITOR_TOP = 28;
static constexpr int EDITOR_LINE_HEIGHT = 11;
static constexpr int EDITOR_CURSOR_HEIGHT = 10;
static constexpr char EDITOR_MORE_ABOVE = '^';
static constexpr char EDITOR_MORE_BELOW = 'v';
static constexpr char NEWLINE_TEXT[] = "\n";
/// A column far right of every line, for End.
static constexpr uint16_t LINE_END_COL = 0xFFFF;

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
    fits_ = nullptr;
    hintOverride_ = nullptr;
    placeholder_ = nullptr;
    allowNewline_ = false;
    kbdMode_ = KeyboardInput::instance().isConnected();
    cursor_ = len_;
    scrollLine_ = 0;
    fullRedraw_ = false;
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
    cursor_ = 0;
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
 * \brief Whether the current text passes the caller's fits check, if any.
 */
bool T9InputView::accepts() const {
    return !fits_ || fits_(text_);
}

/**
 * \brief Appends one UTF-8 character if it fits within `maxLen_` bytes and
 *        the text still passes the fits check.
 * \param ch Start of the character.
 * \return `true` if the character was appended.
 */
bool T9InputView::appendChar(const char* ch) {
    const uint8_t n = charLen(ch);
    if (len_ + n > maxLen_) return false;
    const uint16_t oldLen = len_;
    memcpy(text_ + len_, ch, n);
    len_ += n;
    text_[len_] = '\0';
    if (accepts()) return true;
    len_ = oldLen;
    text_[len_] = '\0';
    return false;
}

/**
 * \brief Replaces the last character of the text if the replacement fits.
 * \param ch Start of the replacement UTF-8 character.
 * \return `true` if the character was replaced.
 */
bool T9InputView::replaceLastChar(const char* ch) {
    const uint16_t start = lastCharStart();
    const uint8_t n = charLen(ch);
    const uint16_t oldLen = len_;
    if (start + n > maxLen_ || oldLen - start > MAX_UTF8_CHAR_LEN) return false;
    char old[MAX_UTF8_CHAR_LEN] = {};
    memcpy(old, text_ + start, oldLen - start);
    memcpy(text_ + start, ch, n);
    len_ = start + n;
    text_[len_] = '\0';
    if (accepts()) return true;
    memcpy(text_ + start, old, oldLen - start);
    len_ = oldLen;
    text_[len_] = '\0';
    return false;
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
        cursor_ = len_;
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
    const uint16_t oldLen = len_;
    const auto added = static_cast<uint16_t>(core::utf8PrefixLen(text, maxLen_ - len_));
    memcpy(text_ + len_, text, added);
    len_ += added;
    text_[len_] = '\0';
    while (len_ > oldLen && !accepts()) {
        len_ = lastCharStart();
        text_[len_] = '\0';
    }
    lastKey_ = 0;
    charIndex_ = 0;
    cursor_ = len_;
    dirty_ = true;
    return static_cast<uint16_t>(len_ - oldLen);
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
    syncKeyboardMode();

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
void T9InputView::save() {
    commitCharacter();
    if (!onSave_) return;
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

InputResult T9InputView::onKey(char key) {
    syncKeyboardMode();
    switch (key) {
        case KEY_YES:  // Confirm
            save();
            return InputResult::CONSUMED;  // Already popped ourselves

        case KEY_NO:  // Backspace
            if (kbdMode_) {
                commitCharacter();
                textedit::backspace({text_, &len_, maxLen_, fits_}, &cursor_);
                dirty_ = true;
            } else {
                backspace();
            }
            return InputResult::CONSUMED;

        default:
            if (key >= '0' && key <= '9') {
                processKey(key);
                cursor_ = len_;
                return InputResult::CONSUMED;
            }
            return InputResult::IGNORED;
    }
}

void T9InputView::syncKeyboardMode() {
    const bool keyboard = KeyboardInput::instance().isConnected();
    if (keyboard == kbdMode_) return;
    commitCharacter();
    kbdMode_ = keyboard;
    cursor_ = len_;
    scrollLine_ = 0;
    fullRedraw_ = true;
    dirty_ = true;
}

bool T9InputView::takeFullRedraw() {
    const bool full = fullRedraw_;
    fullRedraw_ = false;
    return full;
}

InputResult T9InputView::onKeyboard(const KeyboardEvent& ev) {
    using Kind = KeyboardEvent::Kind;
    syncKeyboardMode();
    if (!kbdMode_) return InputResult::IGNORED;
    commitCharacter();

    hal::IDisplay* display = hal::getDisplayInstance();
    const uint16_t cols = display ? (display->getWidth() - TEXT_MARGIN * 2) / GLYPH_WIDTH : 1;
    const textedit::Buffer buf{text_, &len_, maxLen_, fits_};
    const textedit::LineCol at = textedit::locate(text_, len_, cols, cursor_);
    switch (ev.kind) {
        case Kind::TEXT:
            if (!textedit::insert(buf, &cursor_, ev.text)) {
                ui::showToastError(ui::tr("core.t9_full"), 800);
            }
            break;
        case Kind::ENTER:
            if (!ev.shift) {
                save();
                return InputResult::CONSUMED;
            }
            if (allowNewline_ && !textedit::insert(buf, &cursor_, NEWLINE_TEXT)) {
                ui::showToastError(ui::tr("core.t9_full"), 800);
            }
            break;
        case Kind::ESCAPE:
            return onCancel();
        case Kind::BACKSPACE:
            textedit::backspace(buf, &cursor_);
            break;
        case Kind::DELETE:
            textedit::deleteForward(buf, cursor_);
            break;
        case Kind::LEFT:
            cursor_ = textedit::prevChar(text_, cursor_);
            break;
        case Kind::RIGHT:
            cursor_ = textedit::nextChar(text_, len_, cursor_);
            break;
        case Kind::UP:
            cursor_ = at.line == 0 ? 0 : textedit::offsetAt(text_, len_, cols, at.line - 1, at.col);
            break;
        case Kind::DOWN:
            cursor_ = at.line + 1 >= textedit::lineCount(text_, len_, cols)
                          ? len_
                          : textedit::offsetAt(text_, len_, cols, at.line + 1, at.col);
            break;
        case Kind::HOME:
            cursor_ = textedit::offsetAt(text_, len_, cols, at.line, 0);
            break;
        case Kind::END:
            cursor_ = textedit::offsetAt(text_, len_, cols, at.line, LINE_END_COL);
            break;
        default:
            return InputResult::IGNORED;
    }
    dirty_ = true;
    return InputResult::CONSUMED;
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
    if (kbdMode_) return ui::tr(allowNewline_ ? "core.hint_kbd_input_nl" : "core.hint_kbd_input");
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

    if (renderKeyboardEditor(partial, '\0', nullptr)) return;

    const uint16_t width = display->getWidth();
    const uint16_t height = display->getHeight();

    if (!partial || takeFullRedraw()) {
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

bool T9InputView::renderKeyboardEditor(bool partial, char mask, const char* countSuffix) {
    syncKeyboardMode();
    if (!kbdMode_) return false;
    hal::IDisplay* display = hal::getDisplayInstance();
    auto* gfx = display ? static_cast<Gdey029T94*>(display->getNativeHandle()) : nullptr;
    if (!gfx) return true;

    const uint16_t width = display->getWidth();
    const uint16_t height = display->getHeight();
    const uint16_t cols = (width - TEXT_MARGIN * 2) / GLYPH_WIDTH;
    const int rows = (height - EDITOR_TOP - layout::FOOTER_HEIGHT) / EDITOR_LINE_HEIGHT;

    if (!partial || takeFullRedraw()) {
        gfx->fillScreen(EPD_WHITE);
    } else {
        gfx->fillRect(0, EDITOR_TOP - 2, width, rows * EDITOR_LINE_HEIGHT + 2, EPD_WHITE);
    }
    gfx->setTextColor(EPD_BLACK);
    gfx->setTextSize(1);
    render::drawHeaderLeft(gfx, title_, TEXT_MARGIN, TITLE_Y, width);

    const textedit::LineCol at = textedit::locate(text_, len_, cols, cursor_);
    if (at.line < scrollLine_) scrollLine_ = at.line;
    if (at.line >= scrollLine_ + rows) scrollLine_ = static_cast<uint16_t>(at.line - rows + 1);

    if (len_ == 0 && placeholder_) {
        gfx->setTextColor(EPD_DARKGREY);
        gfx->setCursor(TEXT_MARGIN, EDITOR_TOP);
        render::printText(gfx, placeholder_);
        gfx->setTextColor(EPD_BLACK);
    }
    uint16_t start = 0;
    uint16_t end = 0;
    int row = 0;
    for (; row < rows && textedit::lineSpan(text_, len_, cols, scrollLine_ + row, &start, &end); ++row) {
        gfx->setCursor(TEXT_MARGIN, EDITOR_TOP + row * EDITOR_LINE_HEIGHT);
        for (uint16_t i = start; i < end;) {
            uint32_t codepoint = 0;
            const size_t bytes = core::decodeUtf8(text_ + i, &codepoint);
            if (text_[i] != '\n') {
                const uint8_t glyph = bytes ? core::cp437::fromUnicode(codepoint) : 0;
                gfx->print(mask ? mask : (glyph ? static_cast<char>(glyph) : NO_GLYPH));
            }
            i += bytes ? bytes : 1;
        }
    }
    const int cursorRow = at.line - scrollLine_;
    gfx->fillRect(TEXT_MARGIN + at.col * GLYPH_WIDTH - 1, EDITOR_TOP + cursorRow * EDITOR_LINE_HEIGHT - 1,
                  1, EDITOR_CURSOR_HEIGHT, EPD_BLACK);
    const int markerX = width - GLYPH_WIDTH;
    if (scrollLine_ > 0) {
        gfx->setCursor(markerX, EDITOR_TOP);
        gfx->print(EDITOR_MORE_ABOVE);
    }
    if (scrollLine_ + rows < textedit::lineCount(text_, len_, cols)) {
        gfx->setCursor(markerX, EDITOR_TOP + (rows - 1) * EDITOR_LINE_HEIGHT);
        gfx->print(EDITOR_MORE_BELOW);
    }

    char countStr[32];
    snprintf(countStr, sizeof(countStr), "%u/%u %s", len_, maxLen_, countSuffix ? countSuffix : "");
    render::drawFooterBar(gfx, width, height, countStr, getFooterHint(), true);
    dirty_ = false;
    return true;
}

/**
 * \brief Draws the text as CP437 glyphs with the cursor: the pending multi-tap
 *        character inverted, otherwise a bar after the text. Text wider than
 *        the box scrolls: the end with the cursor stays visible and a marker
 *        stands in front of it.
 * \param gfx Display drawing context, cursor at the start of the text.
 * \param mask Glyph drawn for every committed character, or `\\0` for the text itself.
 * \return void
 */
void T9InputView::drawText(Gdey029T94* gfx, char mask) const {
    const int slots = (gfx->width() - TEXT_MARGIN * 2 - TEXT_BOX_PADDING) / GLYPH_WIDTH -
                      (cursorActive_ ? 0 : 1);
    int glyphs = 0;
    for (uint16_t i = 0; i < len_;) {
        uint32_t codepoint = 0;
        const size_t bytes = core::decodeUtf8(text_ + i, &codepoint);
        i += bytes ? bytes : 1;
        ++glyphs;
    }
    int skip = glyphs > slots ? glyphs - (slots - 1) : 0;
    if (skip > 0) gfx->print(SCROLL_MARKER);

    const uint16_t pending = cursorActive_ ? lastCharStart() : len_;
    for (uint16_t i = 0; i < len_;) {
        uint32_t codepoint = 0;
        const size_t bytes = core::decodeUtf8(text_ + i, &codepoint);
        if (skip > 0) {
            --skip;
            i += bytes ? bytes : 1;
            continue;
        }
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
