#pragma once

#include "cdc_ui/IView.h"
#include <cstdint>

namespace cdc::ui {

/**
 * BLE pairing prompt view.
 *
 * Shown when a remote peer requests Numeric Comparison or Passkey Entry
 * pairing. Displays the 6-digit code (the code the host shows, or the passkey
 * to type into the host) and waits for the user to accept (Y) or reject (N).
 * On timeout, the prompt rejects automatically; closed in any other way without
 * an answer, it rejects as well. It closes by itself when its pairing no longer
 * waits (completed, failed or link dropped). Shown with
 * ViewStack::showModalPrompt(), so it takes only keys pressed after it is drawn
 * and never appears over a PIN entry.
 *
 * Keys:
 *   Y = Accept pairing (sends respondToPairing(handle, code, true))
 *   N = Reject pairing
 */
class BlePairingPromptView : public ViewBase {
public:
    /**
     * Configure the prompt and reset timeout.
     * \param connHandle BLE connection handle being paired.
     * \param passkey Six-digit code: shown by the remote host, or to be typed into it.
     * \param passkeyEntry `true` when the user types the code into the remote host.
     * \param timeoutMs Timeout in milliseconds before automatic rejection.
     */
    void prepare(uint16_t connHandle, uint32_t passkey, bool passkeyEntry,
                 uint32_t timeoutMs = 30000);

    /**
     * Names what the pairing grants: a badge pairing (transfer only) or the
     * pairing of a host. Cleared to a host pairing by prepare().
     */
    void setBadgePairing(bool badgePairing) { badgePairing_ = badgePairing; }

    /** \return true while the prompt is shown. */
    bool isOpen() const { return open_; }

    /**
     * Install an accept handler used when the badge is locked. When set, pressing
     * Y dismisses the prompt and invokes the handler (which drives PIN-unlock)
     * instead of accepting the pairing directly. Cleared by prepare().
     */
    void setOnLockedAccept(void (*cb)(void*), void* userData) {
        onLockedAccept_ = cb;
        lockedAcceptUd_ = userData;
    }

    /**
     * Answers the pairing request and hides the prompt, which must be the top
     * modal.
     * \param accept `true` to accept the pairing, `false` to reject it.
     */
    void respond(bool accept);

    // IView
    void render(bool partial) override;
    InputResult onKey(char key) override;
    InputResult onCancel() override;
    void onTick(uint32_t nowMs) override;
    void onEnter(void* context) override;
    void onExit() override;
    bool isConfirmation() const override { return true; }
    const char* getName() const override { return "BlePairingPromptView"; }
    const char* getFooterHint() const override;
    void describe(IDescribeSink& sink, DescribeDetail detail) const override;

private:
    uint16_t connHandle_ = 0xFFFF;
    uint32_t passkey_ = 0;
    bool passkeyEntry_ = false;
    bool badgePairing_ = false;
    bool open_ = false;
    uint32_t timeoutMs_ = 30000;
    uint32_t enteredAtMs_ = 0;
    bool responded_ = false;
    void (*onLockedAccept_)(void*) = nullptr;
    void* lockedAcceptUd_ = nullptr;

    /** Answers the pairing request once; the prompt stays shown. */
    void answer(bool accept);
};

} // namespace cdc::ui
