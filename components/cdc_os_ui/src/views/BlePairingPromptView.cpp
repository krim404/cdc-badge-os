/**
 * \file
 * \brief BLE pairing prompt view implementation.
 */

#include "cdc_os_ui/views/BlePairingPromptView.h"
#include "cdc_ui/BuiltinFont.h"
#include "cdc_views/KeyCodes.h"
#include "cdc_views/RenderHelpers.h"
#include "cdc_hal/IBluetoothController.h"
#include "cdc_hal/IDisplay.h"
#include "cdc_ui/I18n.h"
#include "cdc_ui/ViewStack.h"
#include "cdc_log.h"

#include <goodisplay/gdey029T94.h>
#include <cstdio>
#include <cstring>

static const char* TAG = "BLE_PAIR_UI";

namespace cdc::ui {

/// Text size of the pairing code.
static constexpr uint8_t CODE_TEXT_SIZE = 3;

/**
 * \brief Prints a CP437 line in the built-in font centered on \p centerX.
 * \param gfx Display drawing context.
 * \param text CP437 text, one byte per glyph.
 * \param centerX Horizontal center in pixels.
 * \param y Top of the line.
 * \param size Text size.
 */
static void printCentered(Gdey029T94* gfx, const char* text, int centerX, int y, uint8_t size) {
    const int width = static_cast<int>(strlen(text)) * BUILTIN_GLYPH_W * size;
    gfx->setTextSize(size);
    gfx->setCursor(centerX - width / 2, y);
    render::printText(gfx, text);
}

void BlePairingPromptView::prepare(uint16_t connHandle, uint32_t passkey,
                                    bool passkeyEntry, uint32_t timeoutMs) {
    connHandle_ = connHandle;
    passkey_ = passkey;
    passkeyEntry_ = passkeyEntry;
    badgePairing_ = false;
    timeoutMs_ = timeoutMs;
    responded_ = false;
    enteredAtMs_ = 0;
    onLockedAccept_ = nullptr;
    lockedAcceptUd_ = nullptr;
    dirty_ = true;
}

void BlePairingPromptView::onEnter(void* context) {
    (void)context;
    open_ = true;
    dirty_ = true;
}

void BlePairingPromptView::onExit() {
    open_ = false;
    if (!responded_) {
        LOG_W(TAG, "Pairing prompt closed without answer, rejecting");
        answer(false);
    }
}

void BlePairingPromptView::onTick(uint32_t nowMs) {
    if (responded_) return;
    auto* ble = hal::getBluetoothControllerInstance();
    if (!ble || !ble->isPairingPending(connHandle_, passkey_)) {
        LOG_I(TAG, "Pairing no longer waits, closing prompt");
        responded_ = true;
        ViewStack::instance().hideModal();
        return;
    }
    if (enteredAtMs_ == 0) {
        enteredAtMs_ = nowMs;
        return;
    }
    if (nowMs - enteredAtMs_ >= timeoutMs_) {
        LOG_W(TAG, "Pairing prompt timed out, rejecting");
        respond(false);
    }
}

/**
 * \brief Rejects the pairing like N.
 * \return Input handling result for the view stack.
 */
InputResult BlePairingPromptView::onCancel() {
    return onKey(KEY_NO);
}

const char* BlePairingPromptView::getFooterHint() const {
    return tr("core.ble_pair_buttons");
}

InputResult BlePairingPromptView::onKey(char key) {
    if (responded_) return InputResult::CONSUMED;

    if (key == KEY_YES) {
        if (onLockedAccept_) {
            // Locked: do not pair yet. Dismiss the prompt and hand off to the
            // PIN-unlock flow; the pairing is accepted only once the PIN succeeds.
            responded_ = true;
            ViewStack::instance().hideModal();
            onLockedAccept_(lockedAcceptUd_);
        } else {
            respond(true);
        }
        return InputResult::CONSUMED;
    }
    if (key == KEY_NO) {
        respond(false);
        return InputResult::CONSUMED;
    }
    return InputResult::IGNORED;
}

void BlePairingPromptView::answer(bool accept) {
    responded_ = true;
    auto* ble = hal::getBluetoothControllerInstance();
    if (ble) {
        ble->respondToPairing(connHandle_, passkey_, accept);
    }
    LOG_I(TAG, "Pairing %s by user", accept ? "accepted" : "rejected");
}

void BlePairingPromptView::respond(bool accept) {
    answer(accept);
    ViewStack::instance().removeModal(this);
}

/// Bytes of the passkey digits with the terminator.
static constexpr size_t CODE_DIGITS_LEN = hal::PASSKEY_DIGITS + 1;
/// Bytes of the passkey as shown, "123 456", with its terminator.
static constexpr size_t CODE_SHOWN_LEN = hal::PASSKEY_DIGITS + 2;
/// Digits of each of the two shown groups.
static constexpr size_t CODE_GROUP = hal::PASSKEY_DIGITS / 2;

/// Base of the passkey digits.
static constexpr uint32_t DECIMAL = 10;

/** \brief Writes the digits of the passkey, zero-padded. */
static void formatDigits(uint32_t passkey, char (&out)[CODE_DIGITS_LEN]) {
    passkey %= hal::PASSKEY_RANGE;
    for (size_t i = hal::PASSKEY_DIGITS; i-- > 0; passkey /= DECIMAL) {
        out[i] = static_cast<char>('0' + passkey % DECIMAL);
    }
    out[hal::PASSKEY_DIGITS] = '\0';
}

/** \brief Writes the passkey as the prompt shows it: two groups of digits. */
static void formatCode(const char (&digits)[CODE_DIGITS_LEN], char (&out)[CODE_SHOWN_LEN]) {
    std::memcpy(out, digits, CODE_GROUP);
    out[CODE_GROUP] = ' ';
    std::memcpy(out + CODE_GROUP + 1, digits + CODE_GROUP, CODE_DIGITS_LEN - CODE_GROUP);
}

void BlePairingPromptView::describe(IDescribeSink& sink, DescribeDetail detail) const {
    char digits[CODE_DIGITS_LEN];
    formatDigits(passkey_, digits);
    char shown[CODE_SHOWN_LEN];
    formatCode(digits, shown);
    const ShownValue code{shown, digits};
    describeCaptured(sink, detail, spellShownLine, &code);
}

void BlePairingPromptView::render(bool partial) {
    (void)partial;

    auto* display = hal::getDisplayInstance();
    if (!display) return;
    auto* gfx = static_cast<Gdey029T94*>(display->getNativeHandle());
    if (!gfx) return;

    constexpr int BOX_W = 240;
    constexpr int BOX_H = 96;
    const int boxX = (display->getWidth() - BOX_W) / 2;
    const int boxY = (display->getHeight() - BOX_H) / 2;

    render::drawDialogFrame(gfx, boxX, boxY, BOX_W, BOX_H);

    gfx->setTextColor(EPD_BLACK);
    const int centerX = boxX + BOX_W / 2;

    printCentered(gfx, tr("core.ble_pair_request"), centerX, boxY + 12, 1);

    char digits[CODE_DIGITS_LEN];
    formatDigits(passkey_, digits);
    char codeBuf[CODE_SHOWN_LEN];
    formatCode(digits, codeBuf);
    printCentered(gfx, codeBuf, centerX, boxY + 30, CODE_TEXT_SIZE);

    printCentered(gfx, tr(badgePairing_ ? "core.ble_pair_kind_badge" : "core.ble_pair_kind_host"),
                  centerX, boxY + 57, 1);
    printCentered(gfx, tr(passkeyEntry_ ? "core.ble_pair_type_hint" : "core.ble_pair_compare_hint"),
                  centerX, boxY + 68, 1);
    printCentered(gfx, tr("core.ble_pair_buttons"), centerX, boxY + BOX_H - 16, 1);
    gfx->setTextSize(1);

    clearDirty();
}

} // namespace cdc::ui
