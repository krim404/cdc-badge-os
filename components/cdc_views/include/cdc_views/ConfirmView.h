#pragma once

#include "cdc_ui/IView.h"
#include "cdc_ui/BuiltinFont.h"
#include <cstdint>

namespace cdc::ui {

/**
 * ConfirmView - Y/N confirmation dialog
 *
 * Shows a message with Y (confirm) and N (cancel) options.
 * Useful for "Are you sure?" type dialogs.
 *
 * Keys:
 *   Y = Confirm (triggers onConfirm callback)
 *   N = Cancel (triggers onCancel callback or pops view)
 */
class ConfirmView : public ViewBase {
public:
    enum class Icon : uint8_t {
        NONE = 0,
        QUESTION,
        WARNING,
        ERROR
    };

    /// Message capacity in bytes, terminator included: the seven lines of at
    /// most 32 characters the panel shows.
    static constexpr uint16_t MAX_MSG_LEN = 7 * 32;

    /// Time a dialog of showPrompt() is on the panel before it takes a Y.
    static constexpr uint32_t PROMPT_MIN_SHOWN_MS = 1000;

    using ConfirmCallback = void(*)(void* userData);
    using CancelCallback = void(*)(void* userData);

    /**
     * Initialize confirm dialog with the default key hint
     * @param message Question/message to display
     * @param icon Optional icon
     */
    void init(const char* message, Icon icon = Icon::QUESTION);

    /**
     * \brief Sets the i18n key of the hint for Y and N; a static string.
     */
    void setHintKey(const char* key) { hintKey_ = key; }

    /**
     * Set confirm (Y) callback
     */
    void setOnConfirm(ConfirmCallback callback, void* userData = nullptr) {
        onConfirm_ = callback;
        confirmUserData_ = userData;
    }

    /**
     * Set cancel (N) callback (optional - defaults to just closing)
     */
    void setOnCancel(CancelCallback callback, void* userData = nullptr) {
        onCancel_ = callback;
        cancelUserData_ = userData;
    }

    /**
     * \brief Shows the dialog for a request the user did not start, e.g. of a
     *        USB or Bluetooth host: ViewStack::showModalPrompt(), and Y counts
     *        only once the drawn dialog was up for PROMPT_MIN_SHOWN_MS.
     * \return false, with nothing shown, while a PIN entry is the current view
     *         or the modal is refused.
     */
    bool showPrompt();

    // IView implementation
    void render(bool partial) override;
    InputResult onKey(char key) override;
    InputResult onCancel() override;
    bool isConfirmation() const override { return true; }
    const char* getName() const override { return "ConfirmView"; }
    /** \brief The message as given, after the meaning of a warning or error icon, then the keys. */
    void describe(IDescribeSink& sink, DescribeDetail detail) const override;
    bool capturesText() const override { return false; }
    const char* getFooterHint() const override;

private:
    static constexpr int BOX_WIDTH = 220;
    static constexpr int BOX_HEIGHT = 60;        ///< Minimum box height (two message lines).
    static constexpr int LINE_HEIGHT = 12;       ///< Message line pitch in pixels.
    static constexpr int TEXT_TOP = 20;          ///< First message line below the box top.
    static constexpr int TEXT_MARGIN = 10;       ///< Clearance between text and the box sides.
    static constexpr int HINT_AREA_HEIGHT = 16;  ///< Box space below the last line slot, holds the hint.
    static constexpr int HINT_BOTTOM = 12;       ///< Hint top above the box bottom.

    static constexpr const char* DEFAULT_HINT_KEY = "core.hint_approve_deny";

    char message_[MAX_MSG_LEN] = {};
    const char* hintKey_ = DEFAULT_HINT_KEY;
    Icon icon_ = Icon::QUESTION;
    ConfirmCallback onConfirm_ = nullptr;
    CancelCallback onCancel_ = nullptr;
    void* confirmUserData_ = nullptr;
    void* cancelUserData_ = nullptr;
    int64_t acceptFromUs_ = 0;  ///< Y is ignored before this time.
};

// ============================================================================
// Convenience Functions
// ============================================================================

/**
 * Show a confirmation dialog (modal)
 * @param message Question to display
 * @param onConfirm Callback when Y is pressed
 * @param onCancel Callback when N is pressed (optional)
 * @param icon Icon type
 * @param userData User data passed to callbacks
 */
void showConfirm(const char* message,
                 ConfirmView::ConfirmCallback onConfirm,
                 ConfirmView::CancelCallback onCancel = nullptr,
                 ConfirmView::Icon icon = ConfirmView::Icon::QUESTION,
                 void* userData = nullptr);

/**
 * Show a simple Y/N confirm and return result via callback
 * Shorthand for common "Are you sure?" pattern
 */
inline void askConfirm(const char* message, ConfirmView::ConfirmCallback onYes, void* userData = nullptr) {
    showConfirm(message, onYes, nullptr, ConfirmView::Icon::QUESTION, userData);
}

} // namespace cdc::ui
