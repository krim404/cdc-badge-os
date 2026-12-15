#pragma once

#include "cdc_ui/IView.h"
#include <cstdint>

class Adafruit_GFX;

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

    using ConfirmCallback = void(*)(void* userData);
    using CancelCallback = void(*)(void* userData);

    /**
     * Initialize confirm dialog
     * @param message Question/message to display
     * @param icon Optional icon
     */
    void init(const char* message, Icon icon = Icon::QUESTION);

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

    // IView implementation
    void render(bool partial) override;
    InputResult onKey(char key) override;
    InputResult onCancel() override;
    bool isConfirmation() const override { return true; }
    const char* getName() const override { return "ConfirmView"; }
    const char* getFooterHint() const override;
#if FEATURE_AGENT_DEBUG
    void describe(core::JsonWriter& w) const override;
#endif

private:
    static constexpr int BOX_WIDTH = 220;
    static constexpr int BOX_HEIGHT = 60;        ///< Minimum box height (two message lines).
    static constexpr int GLYPH_WIDTH = 6;        ///< Built-in font advance in pixels.
    static constexpr int LINE_HEIGHT = 12;       ///< Message line pitch in pixels.
    static constexpr int TEXT_TOP = 20;          ///< First message line below the box top.
    static constexpr int TEXT_MARGIN = 10;       ///< Clearance between text and the box sides.
    static constexpr int HINT_AREA_HEIGHT = 16;  ///< Box space below the last line slot, holds the hint.
    static constexpr int HINT_BOTTOM = 12;       ///< Hint top above the box bottom.

    int wrapMessage(Adafruit_GFX* gfx, int textX, int textY, int maxLineWidth, int maxLines) const;

    char message_[MAX_MSG_LEN] = {};
    Icon icon_ = Icon::QUESTION;
    ConfirmCallback onConfirm_ = nullptr;
    CancelCallback onCancel_ = nullptr;
    void* confirmUserData_ = nullptr;
    void* cancelUserData_ = nullptr;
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
