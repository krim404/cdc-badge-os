/**
 * PinEntryView Implementation
 *
 * Secure PIN code input with masked display.
 * Errors are shown via MessageBox overlay.
 */

#include "cdc_views/PinEntryView.h"
#include "cdc_views/KeyCodes.h"
#include "cdc_views/KeysOnRelease.h"
#include "cdc_views/MessageBox.h"
#include "cdc_views/RenderHelpers.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_core/PinManager.h"
#include "cdc_ui/I18n.h"
#include "cdc_hal/IDisplay.h"
#include "cdc_log.h"
#include "mbedtls/platform_util.h"
#include <goodisplay/gdey029T94.h>
#include <cstring>

static const char* TAG = "PinEntryView";

/**
 * \brief Display layout constants.
 */
static constexpr int TITLE_Y = 15;
static constexpr int PIN_Y = 50;
static constexpr int PIN_DOT_SIZE = 16;
static constexpr int PIN_DOT_SPACING = 24;
static constexpr int RETRIES_Y = 80;

/** \brief Toast message display durations in milliseconds. */
static constexpr uint32_t TOAST_DURATION_SHORT_MS = 1500;
static constexpr uint32_t TOAST_DURATION_LONG_MS = 3000;
static constexpr uint32_t MS_PER_S = 1000;

/** \brief Refresh interval for the lockout countdown display. */
static constexpr uint32_t LOCKOUT_REFRESH_MS = 1000;

/** \brief Minimum PIN length of a view unbound from the badge PIN. */
static constexpr uint8_t UNBOUND_MIN_LENGTH = 1;

namespace cdc::ui {

/**
 * \brief Initializes PIN entry configuration and clears current input.
 * \param title Title text shown in the view.
 * \param maxPinLength Maximum accepted PIN length.
 * \param maxAttempts Maximum allowed attempts before lockout handling.
 * \return void
 */
void PinEntryView::init(const char* title, uint8_t maxPinLength, uint8_t maxAttempts) {
    title_ = title;
    maxLength_ = maxPinLength > MAX_PIN_LENGTH ? MAX_PIN_LENGTH : maxPinLength;
    maxAttempts_ = maxAttempts;
    attempts_ = 0;
    setBadgePinBound(true);
    clear();
    dirty_ = true;
}

/**
 * \brief Binds the view to the badge PIN state in PinManager or detaches it.
 * \param bound true for the system PIN entry, false for any other PIN input.
 * \return void
 */
void PinEntryView::setBadgePinBound(bool bound) {
    badgeBound_ = bound;
    minLength_ = bound ? core::PinManager::BADGE_PIN_MIN : UNBOUND_MIN_LENGTH;
    dirty_ = true;
}

/**
 * \brief Resets entry state when the view is entered.
 * \param context Optional view context (unused).
 * \return void
 */
void PinEntryView::onEnter(void* context) {
    (void)context;
    clear();
    refreshBlock();
    if (onLongConfirm_) setViewKeysOnRelease(true);
    dirty_ = true;
}

/**
 * \brief Wipes the entered digits and restores immediate key presses when the
 *        view is removed.
 * \return void
 */
void PinEntryView::onExit() {
    clear();
    if (onLongConfirm_) setViewKeysOnRelease(false);
    ViewBase::onExit();
}

/**
 * \brief Re-applies key presses on release when the view is shown again.
 * \return void
 */
void PinEntryView::onResume() {
    ViewBase::onResume();
    if (onLongConfirm_) setViewKeysOnRelease(true);
}

/**
 * \brief Restores immediate key presses while another view covers this one.
 * \return void
 */
void PinEntryView::onPause() {
    if (onLongConfirm_) setViewKeysOnRelease(false);
    ViewBase::onPause();
}

/**
 * \brief Wipes the internal PIN buffer.
 * \return void
 */
void PinEntryView::clear() {
    mbedtls_platform_zeroize(buffer_, sizeof(buffer_));
    length_ = 0;
}

/**
 * \brief Appends a digit to the PIN buffer.
 * \param digit Numeric digit character.
 * \return void
 */
void PinEntryView::addDigit(char digit) {
    if (length_ >= maxLength_ || !takesDigits()) return;

    buffer_[length_++] = digit;
    buffer_[length_] = '\0';
    dirty_ = true;
}

/**
 * \brief Removes the last digit from the PIN buffer.
 * \return void
 */
void PinEntryView::backspace() {
    if (length_ > 0 && takesDigits()) {
        buffer_[--length_] = '\0';
        dirty_ = true;
    }
}

/**
 * \brief Reads why the badge PIN is blocked (nothing for an unbound view) and
 *        derives the lockout flag from it and from the attempt limit.
 * \return void
 */
void PinEntryView::refreshBlock() {
    const core::PinManager::BadgeBlock block = badgeBound_
        ? core::PinManager::instance().getBadgeBlock()
        : core::PinManager::BadgeBlock::NONE;
    if (block != block_) {
        block_ = block;
        dirty_ = true;
    }
    lockedOut_ = block_ != core::PinManager::BadgeBlock::NONE || attemptsExhausted();
}

/**
 * \brief Tells whether the view takes digits and a confirmation: always while
 *        not locked out, and during the recovery timer of the badge PIN, so
 *        the verify callback still sees an entry made then.
 * \return `true` if digits are accepted.
 */
bool PinEntryView::takesDigits() const {
    return !lockedOut_ || (badgeBound_ && block_ == core::PinManager::BadgeBlock::TIMER);
}

/**
 * \brief Tells whether an unbound view used up its attempt limit.
 * \return `true` once an unbound view with a limit counted that many wrong PINs.
 */
bool PinEntryView::attemptsExhausted() const {
    return !badgeBound_ && maxAttempts_ > 0 && attempts_ >= maxAttempts_;
}

/**
 * \brief Cancels the entry through the cancel callback, or pops the view
 *        without one.
 * \return Input handling result for the view stack.
 */
InputResult PinEntryView::onCancel() {
    if (onCancel_) {
        onCancel_();
        return InputResult::CONSUMED;
    }
    return InputResult::REQUEST_POP;
}

/**
 * \brief Updates lockout state and periodic countdown refresh of a view bound
 *        to the badge PIN.
 * \param nowMs Current monotonic time in milliseconds.
 * \return void
 */
void PinEntryView::onTick(uint32_t nowMs) {
    if (!badgeBound_) return;
    refreshBlock();

    // Update display every second during lockout to show countdown
    if (block_ == core::PinManager::BadgeBlock::TIMER) {
        static uint32_t lastUpdate = 0;
        if (nowMs - lastUpdate >= LOCKOUT_REFRESH_MS) {
            lastUpdate = nowMs;
            dirty_ = true;
        }
    }
}

/**
 * \brief Returns remaining lockout time.
 * \return Remaining lockout duration in milliseconds.
 */
uint32_t PinEntryView::getLockoutRemaining() const {
    return core::PinManager::instance().getLockoutRemainingMs();
}

/**
 * \brief Verifies the entered PIN via callback and updates UI state.
 * \param onSuccess Callback for a correct PIN.
 * \return void
 */
void PinEntryView::verify(SuccessCallback onSuccess) {
    if (length_ < minLength_) {
        if (showMessages_) {
            showMessage(ui::tr("core.pin_too_short"), MessageIcon::WARNING, TOAST_DURATION_SHORT_MS);
        }
        return;
    }

    if (!onVerify_) {
        // No verify callback, just accept
        if (onSuccess) {
            onSuccess();
        }
        return;
    }

    // The view may be removed from inside the callback: it gets a stack copy
    // and the buffer is wiped before the call.
    char pin[MAX_PIN_LENGTH + 1];
    memcpy(pin, buffer_, sizeof(pin));
    clear();
    dirty_ = true;
    const bool valid = onVerify_(pin);
    mbedtls_platform_zeroize(pin, sizeof(pin));
    if (valid) {
        LOG_I(TAG, "PIN verified successfully");
        if (onSuccess) {
            onSuccess();
        }
    } else {
        onWrongPin();
    }
}

/**
 * \brief Counts a wrong PIN reported after the verify callback.
 * \return void
 */
void PinEntryView::rejectEntry() {
    if (lockedOut_) return;
    clear();
    dirty_ = true;
    onWrongPin();
}

/**
 * \brief Counts a wrong PIN, updates the lockout state, shows the message and
 *        calls the failure callback.
 * \return void
 */
void PinEntryView::onWrongPin() {
    attempts_++;
    LOG_W(TAG, "PIN verification failed, attempt %d", attempts_);

    // PinManager keeps the badge PIN retries persistently; the attempt limit
    // of an unbound view lives in this view.
    refreshBlock();
    if (lockedOut_) {
        if (showMessages_) {
            showMessage(ui::tr("core.locked_out"), MessageIcon::ERROR, TOAST_DURATION_LONG_MS);
        }
    } else if (showMessages_) {
        const bool batteryLow = badgeBound_ && core::PinManager::instance().isBatteryTooLowToStore();
        showMessage(ui::tr(batteryLow ? "core.battery_too_low" : "core.wrong_pin"),
                    MessageIcon::ERROR, TOAST_DURATION_SHORT_MS);
    }
    if (onFailure_) {
        onFailure_(lockedOut_);
    }
}

/**
 * \brief Handles key input for PIN entry and actions.
 * \param key Pressed key code.
 * \return Input handling result for the view stack.
 */
InputResult PinEntryView::onKey(char key) {
    if (!takesDigits()) {
        if (key == KEY_NO) {
            return onCancel();
        }
        if (key == KEY_YES && block_ == core::PinManager::BadgeBlock::RECORD_LOST && onFactoryReset_) {
            onFactoryReset_();
            return InputResult::CONSUMED;
        }
        return InputResult::IGNORED;
    }

    // Handle digits
    if (key >= '0' && key <= '9') {
        addDigit(key);
        return InputResult::CONSUMED;
    }

    switch (key) {
        case KEY_NO: // Backspace or cancel
            if (length_ > 0) {
                backspace();
            } else {
                return onCancel();
            }
            return InputResult::CONSUMED;

        case KEY_YES: // Confirm
            verify(onSuccess_);
            return InputResult::CONSUMED;

        default:
            return InputResult::IGNORED;
    }
}

/**
 * \brief Handles held keys: Y confirms through the long-confirm callback, a
 *        held digit counts as a press.
 * \param key Held key code.
 * \return Input handling result for the view stack.
 */
InputResult PinEntryView::onLongPress(char key) {
    if (lockedOut_ || !onLongConfirm_) {
        return InputResult::IGNORED;
    }
    if (key == KEY_YES) {
        verify(onLongConfirm_);
        return InputResult::CONSUMED;
    }
    if (key >= '0' && key <= '9') {
        return onKey(key);
    }
    return InputResult::IGNORED;
}

/**
 * \brief Returns localized footer hint text.
 * \return Footer hint string.
 */
const char* PinEntryView::getFooterHint() const {
    if (lockedOut_) {
        const bool resetOffered = block_ == core::PinManager::BadgeBlock::RECORD_LOST && onFactoryReset_;
        return ui::tr(resetOffered ? "core.hint_factory_reset" : "core.hint_back");
    }
    if (onLongConfirm_ && longConfirmHintKey_) return ui::tr(longConfirmHintKey_);
    return ui::tr("core.hint_pin_input");
}

const char* PinEntryView::statusText(char* buf, size_t size) const {
    int retries = 0;
    if (badgeBound_) {
        core::PinManager& pm = core::PinManager::instance();
        switch (block_) {
            case core::PinManager::BadgeBlock::TIMER: {
                const uint32_t remainingSec = (pm.getLockoutRemainingMs() + MS_PER_S - 1) / MS_PER_S;
                snprintf(buf, size, "%s: %lus", ui::tr("core.locked_out"), static_cast<unsigned long>(remainingSec));
                return buf;
            }
            case core::PinManager::BadgeBlock::RECORD_LOST:
                return ui::tr("core.pin_record_lost");
            case core::PinManager::BadgeBlock::UNAVAILABLE:
                return ui::tr("core.pin_unavailable");
            case core::PinManager::BadgeBlock::NONE:
                retries = pm.getBadgeRetries();
                break;
        }
    } else if (maxAttempts_ > 0) {
        retries = attempts_ < maxAttempts_ ? maxAttempts_ - attempts_ : 0;
    } else {
        return nullptr;
    }
    snprintf(buf, size, "%s: %d", ui::tr("core.retries"), retries);
    return buf;
}

/**
 * \brief Renders PIN dots, status text, and footer hint.
 * \param partial Indicates partial/full redraw mode.
 * \return void
 */
void PinEntryView::render(bool partial) {
    hal::IDisplay* display = hal::getDisplayInstance();
    if (!display) {
        LOG_E(TAG, "display is null!");
        return;
    }

    auto* gfx = static_cast<Gdey029T94*>(display->getNativeHandle());
    if (!gfx) {
        LOG_E(TAG, "gfx handle is null!");
        return;
    }

    const uint16_t width = display->getWidth();
    const uint16_t height = display->getHeight();

    if (!partial) {
        gfx->fillScreen(EPD_WHITE);
    }

    gfx->setTextColor(EPD_BLACK);

    // Title (centered)
    if (title_) {
        gfx->setTextSize(1);
        render::drawHeaderCentered(gfx, title_, TITLE_Y, width);
    }

    // PIN dots (centered)
    int totalWidth = maxLength_ * PIN_DOT_SIZE + (maxLength_ - 1) * (PIN_DOT_SPACING - PIN_DOT_SIZE);
    int startX = (width - totalWidth) / 2;

    for (uint8_t i = 0; i < maxLength_; i++) {
        int x = startX + i * PIN_DOT_SPACING;
        int y = PIN_Y;

        if (i < length_) {
            // Filled dot for entered digits
            gfx->fillCircle(x + PIN_DOT_SIZE / 2, y + PIN_DOT_SIZE / 2, PIN_DOT_SIZE / 2 - 1, EPD_BLACK);
        } else {
            // Empty dot for remaining positions
            gfx->drawCircle(x + PIN_DOT_SIZE / 2, y + PIN_DOT_SIZE / 2, PIN_DOT_SIZE / 2 - 1, EPD_BLACK);
        }
    }

    // Show remaining retries or the reason of the block
    char statusStr[STATUS_LEN];
    const char* status = statusText(statusStr, sizeof(statusStr));
    if (status) {
        int16_t x1, y1;
        uint16_t w, h;
        gfx->setTextSize(1);
        gfx->getTextBounds(status, 0, 0, &x1, &y1, &w, &h);
        gfx->setCursor((width - w) / 2, RETRIES_Y);
        render::printText(gfx, status);
    }

    // Footer hint
    const char* hint = getFooterHint();
    render::drawFooterBar(gfx, width, height, nullptr, hint, false);

    dirty_ = false;
}

/**
 * \brief Convenience factory/helper function.
 */

static PinEntryView s_sharedPinEntry;

/**
 * \brief Shows a shared PIN entry view instance.
 * \param title View title text.
 * \param onVerify Verification callback.
 * \param onSuccess Success callback.
 * \param maxLength Maximum PIN length.
 * \param minLength Minimum PIN length.
 * \param maxAttempts Maximum retry attempts.
 * \return Pointer to the shared `PinEntryView` instance.
 */
PinEntryView* showPinEntry(const char* title,
                           PinEntryView::VerifyCallback onVerify,
                           PinEntryView::SuccessCallback onSuccess,
                           uint8_t maxLength,
                           uint8_t minLength,
                           uint8_t maxAttempts) {
    s_sharedPinEntry.init(title, maxLength, maxAttempts);
    s_sharedPinEntry.setMinLength(minLength);
    s_sharedPinEntry.setOnVerify(onVerify);
    s_sharedPinEntry.setOnSuccess(onSuccess);
    ViewStack::instance().push(&s_sharedPinEntry);
    return &s_sharedPinEntry;
}

} // namespace cdc::ui
