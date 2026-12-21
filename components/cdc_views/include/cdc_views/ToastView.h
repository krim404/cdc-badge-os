#pragma once

#include "cdc_ui/IView.h"
#include <cstdint>

namespace cdc::ui {

/**
 * ToastView - Temporary overlay message
 *
 * Shows a centered message box with optional icon. The message wraps at
 * word boundaries; the box grows with it up to the panel height.
 * Auto-dismisses after timeout or on Y/N key press.
 *
 * Icons:
 *   NONE = No icon
 *   SUCCESS = Checkmark
 *   ERROR = X mark
 *   INFO = (i) icon
 */
class ToastView : public ViewBase {
public:
    enum class Icon : uint8_t {
        NONE = 0,
        SUCCESS,
        ERROR,
        INFO,
        TASK,
        ALERT
    };

    /**
     * Initialize toast with message and settings
     * @param message Text to display (copied internally)
     * @param icon Icon type
     * @param durationMs Display duration (0 = until dismissed)
     */
    void init(const char* message, Icon icon = Icon::NONE, uint16_t durationMs = 1500,
              bool dismissible = true);

    /**
     * Check if toast should be dismissed
     */
    bool isExpired() const { return expired_; }

    /** \brief Whether the toast has no time limit and waits for Y or N. */
    bool waitsForKey() const { return durationMs_ == 0 && dismissible_; }

    // IView implementation
    void render(bool partial) override;
    InputResult onKey(char key) override;
    InputResult onCancel() override;
    void onTick(uint32_t nowMs) override;
    bool isNotice() const override { return true; }
    const char* getName() const override { return "ToastView"; }
#if FEATURE_AGENT_DEBUG
    void describe(core::JsonWriter& w) const override;
#endif

private:
    static constexpr int BOX_WIDTH = 200;
    static constexpr int BOX_HEIGHT = 50;      ///< Minimum box height (one message line).
    static constexpr int PANEL_HEIGHT = 128;   ///< Height of the e-paper panel in pixels.
    static constexpr int GLYPH_WIDTH = 6;      ///< Built-in font advance in pixels.
    static constexpr int GLYPH_HEIGHT = 8;     ///< Built-in font height in pixels.
    static constexpr int LINE_HEIGHT = 10;     ///< Message line pitch: glyph height plus 2 px.
    static constexpr int TEXT_PAD_Y = 8;       ///< Clearance above the first and below the last line.
    static constexpr int TEXT_LEFT = 15;       ///< Text column start without an icon, from the box left.
    static constexpr int TEXT_LEFT_ICON = 40;  ///< Text column start beside an icon, from the box left.
    static constexpr int TEXT_RIGHT = 8;       ///< Clearance between text and the box right side.
    /// Bytes of the wrapped lines a full-height box holds without an icon, plus NUL.
    static constexpr uint16_t MAX_MSG_LEN =
        (PANEL_HEIGHT - 2 * TEXT_PAD_Y) / LINE_HEIGHT * ((BOX_WIDTH - TEXT_LEFT - TEXT_RIGHT) / GLYPH_WIDTH) + 1;

    char message_[MAX_MSG_LEN] = {};
    Icon icon_ = Icon::NONE;
    uint16_t durationMs_ = 1500;
    uint32_t startMs_ = 0;
    bool started_ = false;
    bool expired_ = false;
    bool dismissible_ = true;
};

// ============================================================================
// Convenience Functions
// ============================================================================

/**
 * Show a toast message (shown as modal overlay)
 * @param message Text to display
 * @param durationMs Duration in ms (default 1500)
 */
void showToast(const char* message, uint16_t durationMs = 1500);

/**
 * Show a success toast with checkmark icon
 */
void showToastSuccess(const char* message, uint16_t durationMs = 1500);

/**
 * Show an error toast with X icon
 */
void showToastError(const char* message, uint16_t durationMs = 1500);

/**
 * Show an info toast with (i) icon
 */
void showToastInfo(const char* message, uint16_t durationMs = 1500);

/**
 * Show a task toast with hourglass icon (default: until dismissed)
 */
void showToastTask(const char* message, uint16_t durationMs = 0);

/**
 * Show an alert toast with warning icon
 */
void showToastAlert(const char* message, uint16_t durationMs = 1500);

/**
 * Show an alert toast without time limit: it stays until Y, N or holding N
 * dismisses it.
 */
void showToastAlertSticky(const char* message);

/** \brief Whether the toast of the show* functions above is on screen. */
bool isToastShown();

/**
 * \brief Whether the toast of the show* functions above is on screen and ends
 *        by itself: it has a time limit, so it does not wait for a key.
 */
bool isTimedToastShown();

/** \brief Closes the toast of the show* functions above, wherever it lies among the modals. */
void hideToast();

} // namespace cdc::ui
