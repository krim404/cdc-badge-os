#pragma once

#include "cdc_ui/IView.h"
#include <cstdint>

class Gdey029T94;

namespace cdc::ui {

/**
 * T9InputView - Multi-tap text input
 *
 * Classic phone-style T9 text entry.
 * Each number key cycles through characters on repeated press.
 *
 * Text is UTF-8 at every interface (initial text, save callback, getText,
 * appendRaw); lengths and limits count UTF-8 bytes. The view converts to
 * CP437 only to draw the glyphs.
 *
 * Keys:
 *   0-9 = Character input (multi-tap)
 *   Long-press 0-9 = Insert digit directly
 *   N = Backspace (short) / Cancel (long)
 *   Y = Confirm (triggers callback)
 *
 * While an external keyboard is connected (KeyboardInput::isConnected()) the
 * view is a full-screen editor instead: multi-line with word wrap and a free
 * cursor (arrows, Home, End), characters insert and Backspace and Delete
 * delete at the cursor, Enter saves, Escape cancels, Shift+Enter adds a
 * newline where setAllowNewline() allows it. The keypad keeps working: Y
 * saves, N deletes before the cursor, the digit keys type multi-tap at the
 * end. Without a keyboard, also when it disconnects mid-edit, the view is the
 * T9 line again with the text kept.
 */
class T9InputView : public ViewBase {
public:
    static constexpr uint16_t MAX_TEXT_LEN = 320;
    static constexpr uint32_t TIMEOUT_MS = 2000;  // Time before character is committed

    /**
     * Save callback (called when Y is pressed, after the view has popped and
     * wiped its own text)
     * @param text Copy of the final UTF-8 text, wiped when the callback returns
     */
    using SaveCallback = void(*)(const char* text);

    /**
     * Cancel callback (called when the user dismisses the view via long-press N).
     * The view pops itself before this fires, so do not call pop() in the handler.
     */
    using CancelCallback = void(*)();

    /**
     * @brief Whether a text is still acceptable, beyond the byte limit.
     *        An edit that makes it return false is refused like a full field.
     */
    using FitsCallback = bool(*)(const char* text);

    /**
     * Initialize T9 input view, wiping the previous text
     * @param title View title (CP437)
     * @param initialText Initial UTF-8 text (optional), cut to whole characters within maxLen
     * @param maxLen Maximum text length in bytes (default MAX_TEXT_LEN)
     */
    virtual void init(const char* title, const char* initialText = nullptr,
                      uint16_t maxLen = MAX_TEXT_LEN);

    /**
     * Report the text spelled for speech output, for a secret such as a
     * password; reset by init()
     */
    void setSpelled(bool on) { spelled_ = on; }

    /**
     * Set save callback (called on Y key)
     */
    void setOnSave(SaveCallback callback) { onSave_ = callback; }

    /**
     * Set cancel callback (called when the view is dismissed without confirming)
     */
    void setOnCancel(CancelCallback callback) { onCancel_ = callback; }

    /**
     * @brief Sets the check the text must pass after every edit; reset by init().
     */
    void setFits(FitsCallback callback) { fits_ = callback; }

    /**
     * Get current UTF-8 text
     */
    const char* getText() const { return text_; }

    /**
     * Get current text length in bytes
     */
    uint16_t getLength() const { return len_; }

    /**
     * Set placeholder text (shown when empty)
     */
    void setPlaceholder(const char* placeholder) { placeholder_ = placeholder; }

    /**
     * Override footer hint for this instance. Pass nullptr to fall back to default.
     */
    void setHint(const char* hint) { hintOverride_ = hint; }

    /**
     * @brief Lets Shift+Enter of the keyboard editor add a newline; reset by init().
     */
    void setAllowNewline(bool allow) { allowNewline_ = allow; }

    /**
     * Force insert a digit (for long-press handling)
     */
    void forceDigit(char key);

    /**
     * Append a UTF-8 string to the buffer (used by the `PASTE` serial command).
     * Appends whole characters up to `maxLen_`. Returns number of bytes actually appended.
     */
    uint16_t appendRaw(const char* text);

    // IView implementation
    void onExit() override;
    void render(bool partial) override;
    InputResult onKey(char key) override;
    InputResult onKeyboard(const KeyboardEvent& ev) override;
    InputResult onLongPress(char key) override;
    InputResult onCancel() override;
    void onTick(uint32_t nowMs) override;
    T9InputView* asT9Input() override { return this; }
    const char* getName() const override { return "T9InputView"; }
    const char* getFooterHint() const override;
    void describe(IDescribeSink& sink, DescribeDetail detail) const override;
    bool capturesText() const override { return false; }

protected:
    static constexpr uint16_t TITLE_MAX_LEN = 48;
    char titleBuf_[TITLE_MAX_LEN + 1] = {0};
    const char* title_ = nullptr;
    const char* placeholder_ = nullptr;
    const char* hintOverride_ = nullptr;
    char text_[MAX_TEXT_LEN + 1] = {0};
    uint16_t len_ = 0;
    uint16_t maxLen_ = MAX_TEXT_LEN;
    SaveCallback onSave_ = nullptr;
    CancelCallback onCancel_ = nullptr;
    FitsCallback fits_ = nullptr;
    bool spelled_ = false;

    // T9 state
    char lastKey_ = 0;
    uint8_t charIndex_ = 0;
    uint32_t lastPressMs_ = 0;
    bool cursorActive_ = false;

    // Keyboard editor state
    bool kbdMode_ = false;         ///< The keyboard editor is shown
    bool allowNewline_ = false;
    bool fullRedraw_ = false;      ///< The mode changed: the next render clears the panel
    uint16_t cursor_ = 0;          ///< Byte offset of the editor cursor
    uint16_t scrollLine_ = 0;      ///< First visual line shown by the editor

    /**
     * @brief Switches between the T9 line and the keyboard editor to match
     *        whether a keyboard is connected; the cursor goes to the end.
     */
    void syncKeyboardMode();
    /// @brief Pops the view and hands a copy of the text to the save callback.
    void save();
    /**
     * @brief Draws the keyboard editor when it is shown.
     * @param partial Partial redraw requested by the view stack.
     * @param mask Glyph for every character, or `\0` for the text itself.
     * @param countSuffix Text after the byte counter, or nullptr.
     * @return false if the T9 line is shown and nothing was drawn.
     */
    bool renderKeyboardEditor(bool partial, char mask, const char* countSuffix);
    /// @return Whether the T9 render must clear the panel, once after a mode change.
    bool takeFullRedraw();

    bool processKey(char key);
    void backspace();
    void wipeText();
    void commitCharacter();
    uint16_t lastCharStart() const;
    bool accepts() const;
    bool appendChar(const char* ch);
    bool replaceLastChar(const char* ch);
    void drawText(Gdey029T94* gfx, char mask) const;

    // T9 helpers
    static const char* getChar(char key, uint8_t index);
    static uint8_t getCharCount(char key);
};

// ============================================================================
// Convenience Functions
// ============================================================================

/**
 * Show a T9 input view and push it to the ViewStack.
 * Simplest possible API for text input.
 *
 * @param title View title
 * @param initialText Initial text (nullptr for empty)
 * @param onSave Called when Y is pressed (save)
 * @param maxLen Maximum text length
 * @return Pointer to the T9InputView (for further configuration)
 *
 * Example:
 *   showT9Input("Enter Name", nullptr,
 *               [](const char* text) { saveToNVS(text); });
 */
T9InputView* showT9Input(const char* title, const char* initialText,
                         T9InputView::SaveCallback onSave, uint16_t maxLen = 128);

} // namespace cdc::ui
