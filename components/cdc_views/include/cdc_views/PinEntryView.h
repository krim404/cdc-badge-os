#pragma once

#include "cdc_ui/IView.h"
#include "cdc_core/PinManager.h"
#include <cstddef>
#include <cstdint>

namespace cdc::ui {

/**
 * PinEntryView - PIN code input
 *
 * Displays PIN entry with masked digits. The entered digits are wiped before
 * the verify callback runs (it receives a copy that is wiped afterwards) and
 * when the view exits.
 * Supports configurable length and max attempts.
 * Errors are shown via MessageBox overlay.
 *
 * Keys:
 *   0-9 = Add digit
 *   N = Backspace (short) / Cancel (empty)
 *   N held = Cancel
 *   Y = Confirm and verify PIN
 *   Y held = Confirm and verify PIN, success goes to the long-confirm
 *            callback (only while one is set)
 *
 * While the badge PIN is blocked (bound view, PinManager::getBadgeBlock())
 * the view shows the reason instead of the retries and takes no digits:
 * N cancels, and Y calls the factory-reset callback while the PIN record is
 * lost. A bound view reports an attempt refused for a battery too low to
 * store it (PinManager::isBatteryTooLowToStore()) instead of a wrong PIN.
 *
 * The attempt limit of init() applies to a view unbound from the badge PIN:
 * it shows the attempts left and, after the last wrong PIN, locks out like a
 * blocked badge PIN. A bound view follows the PinManager counters only.
 */
class PinEntryView : public ViewBase {
public:
    static constexpr uint8_t MAX_PIN_LENGTH = 8;

    /**
     * PIN complete callback
     * @param pin The entered PIN
     * @return true if PIN is correct, false otherwise
     */
    using VerifyCallback = bool(*)(const char* pin);

    /**
     * PIN success callback
     */
    using SuccessCallback = void(*)();

    /**
     * Cancel callback (called by N with an empty PIN and by a held N)
     */
    using CancelCallback = void(*)();

    /**
     * Failure callback (called after invalid PIN)
     * @param lockedOut True if device is now locked out
     */
    using FailureCallback = void(*)(bool lockedOut);

    /**
     * Factory-reset callback (called by Y while the badge PIN record is lost)
     */
    using ResetCallback = void(*)();

    /**
     * Initialize PIN entry view
     * @param title Title text
     * @param maxPinLength Maximum PIN length (default 6)
     * @param maxAttempts Wrong PINs before an unbound view locks out (0 = unlimited)
     */
    void init(const char* title, uint8_t maxPinLength = 6, uint8_t maxAttempts = 3);

    /**
     * \brief Replaces the title and keeps the entry state.
     * \param title Title text; must stay valid while the view uses it.
     */
    void setTitle(const char* title) { title_ = title; dirty_ = true; }

    /**
     * Set verify callback (called when Y is pressed)
     */
    void setOnVerify(VerifyCallback callback) { onVerify_ = callback; }

    /**
     * Set success callback (called after successful verify)
     */
    void setOnSuccess(SuccessCallback callback) { onSuccess_ = callback; }

    /**
     * Set long-confirm callback (optional, nullptr removes it). While set,
     * holding Y verifies the PIN like Y and calls it instead of the success
     * callback, the footer names the gesture and every key acts on release.
     * \param callback Callback for a PIN confirmed by holding Y.
     * \param hintKey I18n key of the footer hint shown while the callback is set.
     */
    void setOnLongConfirm(SuccessCallback callback, const char* hintKey) {
        onLongConfirm_ = callback;
        longConfirmHintKey_ = hintKey;
    }

    /**
     * Set cancel callback (optional)
     */
    void setOnCancel(CancelCallback callback) { onCancel_ = callback; }

    /**
     * Set failure callback (optional)
     */
    void setOnFailure(FailureCallback callback) { onFailure_ = callback; }

    /**
     * Set factory-reset callback (optional). Without one the view offers no
     * way out of a lost PIN record but N.
     */
    void setOnFactoryReset(ResetCallback callback) { onFactoryReset_ = callback; }

    /**
     * Suppress internal error messages (caller handles feedback)
     */
    void setShowMessages(bool enabled) { showMessages_ = enabled; }

    /**
     * Count a wrong PIN that the owner checked after the verify callback
     * accepted the entry: the same message, attempt count, lockout and
     * failure callback as a PIN the verify callback rejects.
     */
    void rejectEntry();

    /**
     * Get current attempt count
     */
    uint8_t getAttempts() const { return attempts_; }

    /**
     * Check if locked out
     */
    bool isLockedOut() const { return lockedOut_; }

    /**
     * Wipe the entered PIN
     */
    void clear();

    /**
     * Reset attempt counter
     */
    void resetAttempts() { attempts_ = 0; refreshBlock(); }

    /**
     * Set minimum PIN length required (default PinManager::BADGE_PIN_MIN,
     * 1 when unbound from the badge PIN)
     * Y will only work if length >= minLength
     */
    void setMinLength(uint8_t minLen) { minLength_ = minLen; }

    /**
     * Bind the view to the badge PIN (the state after init): it shows the
     * remaining retries or the reason of a block from PinManager, takes no
     * digits while the badge PIN is blocked and reports isPinEntry(). Unbound,
     * it reads nothing from PinManager, accepts any non-empty entry and is
     * not a system PIN entry.
     */
    void setBadgePinBound(bool bound);

    /**
     * Get remaining lockout time in seconds (0 if not locked)
     */
    uint32_t getLockoutRemaining() const;

    // IView implementation
    void onEnter(void* context) override;
    void onExit() override;
    void onResume() override;
    void onPause() override;
    void onTick(uint32_t nowMs) override;
    void render(bool partial) override;
    InputResult onKey(char key) override;
    InputResult onLongPress(char key) override;
    InputResult onCancel() override;
    bool isPinEntry() const override { return badgeBound_; }
    const char* getName() const override { return "PinEntryView"; }
    const char* getFooterHint() const override;
    void describe(IDescribeSink& sink, DescribeDetail detail) const override;
    /// Nothing this view draws is captured; describe() reports the digit count.
    bool capturesText() const override { return false; }

private:
    /// Bytes of the status line, terminator included.
    static constexpr size_t STATUS_LEN = 32;

    /**
     * \brief Status line under the dots: retries left or the reason of the
     *        block, nullptr for none.
     * \param buf Buffer for a formatted line, STATUS_LEN bytes.
     */
    const char* statusText(char* buf, size_t size) const;

    const char* title_ = nullptr;
    char buffer_[MAX_PIN_LENGTH + 1] = {};
    uint8_t length_ = 0;
    uint8_t maxLength_ = 6;
    uint8_t minLength_ = 4;
    uint8_t attempts_ = 0;
    uint8_t maxAttempts_ = 3;
    bool lockedOut_ = false;
    core::PinManager::BadgeBlock block_ = core::PinManager::BadgeBlock::NONE;
    bool badgeBound_ = true;

    VerifyCallback onVerify_ = nullptr;
    SuccessCallback onSuccess_ = nullptr;
    SuccessCallback onLongConfirm_ = nullptr;
    const char* longConfirmHintKey_ = nullptr;
    CancelCallback onCancel_ = nullptr;
    FailureCallback onFailure_ = nullptr;
    ResetCallback onFactoryReset_ = nullptr;
    bool showMessages_ = true;

    void refreshBlock();
    bool attemptsExhausted() const;
    bool takesDigits() const;
    void onWrongPin();
    void addDigit(char digit);
    void backspace();
    void verify(SuccessCallback onSuccess);
};

// ============================================================================
// Convenience Functions
// ============================================================================

/**
 * Show a PIN entry view and push it to the ViewStack.
 * Simplest possible API for PIN input.
 *
 * @param title Title text
 * @param onVerify Verification callback (return true if PIN correct)
 * @param onSuccess Called after successful verification
 * @param maxLength Maximum PIN length (default 6)
 * @param minLength Minimum PIN length (default 4)
 * @param maxAttempts Maximum attempts (0 = unlimited, default 3)
 * @return Pointer to the PinEntryView
 *
 * Example (default PIN is "1234"):
 *   showPinEntry("Enter PIN",
 *                [](const char* pin) { return strcmp(pin, "1234") == 0; },
 *                []() { unlockDevice(); });
 */
PinEntryView* showPinEntry(const char* title,
                           PinEntryView::VerifyCallback onVerify,
                           PinEntryView::SuccessCallback onSuccess,
                           uint8_t maxLength = 6,
                           uint8_t minLength = 4,
                           uint8_t maxAttempts = 3);

} // namespace cdc::ui
