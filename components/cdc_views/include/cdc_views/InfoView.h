#pragma once

#include "cdc_ui/IView.h"
#include "cdc_core/Raii.h"
#include "cdc_views/Icons.h"
#include <cstdint>

namespace cdc::ui {

/**
 * InfoView - Scrollable text display
 *
 * Displays multi-line text with vertical scrolling.
 * Good for help screens, about pages, long messages.
 *
 * Keys:
 *   2 = Scroll up
 *   8 = Scroll down
 *   N = Back (REQUEST_POP)
 */
class InfoView : public ViewBase {
public:
    static constexpr uint16_t MAX_TEXT_LEN = 2048;
    static constexpr uint8_t VISIBLE_LINES = 6;
    static constexpr uint8_t LINE_HEIGHT = 14;

    /**
     * Initialize info view
     * @param title View title
     * @param text Text to display (can be multi-line with \n)
     *
     * Replaces title and text and clears the hint, the Y/N callbacks and the
     * menu callback; a caller sets them after init().
     */
    void init(const char* title, const char* text);

    /**
     * Report \p source through \p amend instead of the shown text, e.g. to
     * spell a secret line (describeLines()); init() clears it.
     * @param source The text passed to init(), before wrapping; must stay
     *        valid while the view is on the stack
     * @param amend Decides on each line of \p source
     * @param ctx Passed to \p amend
     */
    void setAmendedText(const char* source, LineAmend amend, const void* ctx = nullptr) {
        amendSource_ = source;
        amend_ = amend;
        amendCtx_ = ctx;
    }

    /**
     * Set custom footer hint
     */
    void setHint(const char* hint) { customHint_ = hint; }

    /**
     * Set a 16x16 icon (Icons.h) left of the title; init() clears it.
     * @param bitmap ICON_BYTES bytes, copied; nullptr for none
     */
    void setTitleIcon(const uint8_t* bitmap);

    /**
     * Set optional Y/N callbacks (for approve/deny prompts)
     * If set, Y/N will trigger callbacks instead of popping the view; a
     * long-press N triggers the N callback as well.
     */
    using YesNoCallback = void(*)(void* userData);
    void setYesNoCallbacks(YesNoCallback onYes, YesNoCallback onNo, void* userData = nullptr) {
        onYes_ = onYes;
        onNo_ = onNo;
        callbackUserData_ = userData;
    }

    /**
     * Set optional context-menu callback (key 3).
     * Pass nullptr to disable.
     */
    using MenuCallback = void(*)(void* userData);
    void setOnMenu(MenuCallback onMenu, void* userData = nullptr) {
        onMenu_ = onMenu;
        menuUserData_ = userData;
    }

    // IView implementation
    void render(bool partial) override;
    InputResult onKey(char key) override;
    InputResult onLongPress(char key) override;
    InputResult onCancel() override;
    /** \brief An approve/deny prompt: both Y and N callbacks are set. */
    bool isConfirmation() const override { return onYes_ && onNo_; }
    const char* getName() const override { return "InfoView"; }
    const char* getFooterHint() const override;
    void describe(IDescribeSink& sink, DescribeDetail detail) const override;
    bool capturesText() const override { return false; }

private:
    static constexpr uint16_t MAX_TITLE_LEN = 64;

    char titleBuf_[MAX_TITLE_LEN];
    uint8_t titleIcon_[ICON_BYTES];
    bool hasTitleIcon_ = false;
    // Body text lives in PSRAM (allocated lazily on first init); the buffer is
    // large and only touched from the main/UI task, so it must not sit in the
    // scarce internal heap.
    cdc::core::PsramUniquePtr<char> textBuf_;
    const char* customHint_ = nullptr;
    uint16_t scrollLine_ = 0;
    uint16_t totalLines_ = 0;
    YesNoCallback onYes_ = nullptr;
    YesNoCallback onNo_ = nullptr;
    void* callbackUserData_ = nullptr;
    MenuCallback onMenu_ = nullptr;
    void* menuUserData_ = nullptr;
    const char* amendSource_ = nullptr;
    LineAmend amend_ = nullptr;
    const void* amendCtx_ = nullptr;

    void scroll(bool down);
    uint16_t countLines() const;
};

// ============================================================================
// Convenience Functions
// ============================================================================

/**
 * Show an info view and push it to the ViewStack.
 * Simplest API for displaying scrollable text.
 *
 * @param title View title
 * @param text Text to display (multi-line with \n)
 * @param hint Optional custom footer hint
 * @return Pointer to the InfoView
 *
 * Example:
 *   showInfo("Help", "Line 1\nLine 2\nLine 3...");
 */
InfoView* showInfo(const char* title, const char* text, const char* hint = nullptr);

} // namespace cdc::ui
