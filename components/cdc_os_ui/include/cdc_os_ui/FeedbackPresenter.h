/**
 * \file
 * \brief Main-task side of the critical-operation feedback (feedback_report.h).
 */

#pragma once

#include <cstdint>

namespace cdc::ui {

/** \brief Registers the English feedback strings. Call once from ui_init. */
void feedbackPresenterInit();

/**
 * \brief Whether a report may be shown now.
 * \param promptHoldsStack A prompt holds the view stack exclusively.
 * \param frameRunning A frame animation plays (FrameSequencer).
 * \param timedToastShown A toast that ends by itself is on screen
 *        (isTimedToastShown()). A toast that waits for a key never holds a
 *        report back: the report shows above it.
 */
constexpr bool feedbackScreenFree(bool promptHoldsStack, bool frameRunning, bool timedToastShown) {
    return !promptHoldsStack && !frameRunning && !timedToastShown;
}

/**
 * \brief Whether the main task drops a key event instead of dispatching it.
 * \param reportWaiting A report waits for display (feedbackReportWaiting()).
 * \param promptHoldsStack A prompt holds the view stack exclusively; reports
 *        wait behind it and it takes the keys.
 * \param frameRunning A frame animation plays (FrameSequencer); reports wait
 *        until it ends, which a plugin animation may never do, and the view
 *        below takes the keys.
 * \param longPress The event is a long press.
 * \param key Key code.
 * \return true while a report waits, no prompt holds the stack and no frame
 *         animation plays, except for a long press of N, the system cancel,
 *         which always passes. A key on a shown report goes to its toast,
 *         which discards it.
 */
constexpr bool feedbackDropsKey(bool reportWaiting, bool promptHoldsStack, bool frameRunning,
                                bool longPress, char key) {
    return reportWaiting && !promptHoldsStack && !frameRunning && !(longPress && key == 'N');
}

/**
 * \brief Whether a report waits for display: queued, also before it is due,
 *        or closed early and due to be shown again. False while another modal
 *        covers the shown report: that modal takes the keys, and the report
 *        waits until it is closed. Main task only.
 */
bool feedbackReportWaiting();

/**
 * \brief Whether a notice may take the screen: no modal, prompt, frame
 *        animation or waiting feedback report holds it. Main task only.
 */
bool noticeScreenFree();

/**
 * \brief Shows feedback reports one at a time and updates the USB drive write
 *        indicator. Main task only.
 *
 * A report is shown while feedbackScreenFree(): no prompt holds the view stack
 * exclusively, no frame animation plays and no toast that ends by itself is
 * on screen. Its toast takes no key, so neither a key press
 * nor injected input closes it; it stays for its full time counted from the
 * completed panel refresh that shows it, then the next report follows. A
 * toast closed by something else (a lock, a language change) before its time
 * was up is shown again; while another modal covers it, its time starts
 * again once the panel shows it uncovered. The write indicator shows from the first host write
 * until the writes pause (MscWriteIndicator); a Y or N press hides it until
 * the next transfer. Closed by anything else (a lock, a language change), it
 * shows again while the writes run on the unlocked badge.
 * \param nowMs Current monotonic time in milliseconds.
 */
void feedbackPresenterTick(uint32_t nowMs);

/** \brief Whether a USB host has the badge enumerated (status bar marker). */
bool feedbackUsbDataActive();

} // namespace cdc::ui
