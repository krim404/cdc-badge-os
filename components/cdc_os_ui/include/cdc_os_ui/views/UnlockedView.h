#pragma once

#include "cdc_os_ui/LockImage.h"
#include "cdc_os_ui/views/PadlockAnimation.h"
#include "cdc_ui/IView.h"
#include "cdc_views/KeyCodes.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace cdc::ui {

class LockScreenView;

/**
 * \brief Screen of the unlocked badge, the counterpart of the lock screen.
 *
 * Sits directly above the lock screen (the root view); the main menu opens
 * above it. Shows the status bar of the lock screen, a large open padlock, the
 * title and the time left until the auto-lock in whole minutes. While the USB
 * keep-unlocked mode is active a second line says that the USB applets stay
 * unlocked; the auto-lock still locks the badge.
 *
 * Entering the view (a correct PIN) plays the padlock animation
 * (PadlockAnimation::Direction::UNLOCK): the closed and the lifted padlock as
 * PARTIAL_LIGHT frames, then the open padlock as a PARTIAL refresh. With
 * custom frames (LockImage::frames()) it plays them backward instead, last to
 * first in the picture box with the status bar and the footer, then the
 * normal unlocked screen. It is skipped under a modal and while the display
 * is failed.
 *
 * Keys:
 *   Y        = open the main menu; ends the animation without its final frame
 *   N        = lock: the view pops, the lock screen is left alone and its
 *              root callback locks the badge; ends the animation without its
 *              final frame
 *   long N   = lock (system cancel, default onCancel())
 *   any other key or long press = shows the final frame at once if the
 *              animation runs, else nothing
 *
 * Drawing is in UnlockedView.cpp; input handling and state are inline here.
 */
class UnlockedView : public ViewBase {
public:
    static constexpr uint32_t MS_PER_MINUTE = 60u * 1000u;

    using Action = void (*)();

    /** \brief Labels of the auto-lock line, inserted as text, never used as a format. */
    struct AutoLockLabels {
        const char* locksIn;     ///< Text in front of the minutes ("Locks in").
        const char* minuteUnit;  ///< Text behind the minutes ("min").
        const char* off;         ///< Whole line while the auto-lock is held off.
    };

    /**
     * \brief Time left until the auto-lock fires.
     * \param timeoutMs Auto-lock timeout.
     * \param idleMs Time since the last key press, on the clock of the timeout.
     * \return Remaining milliseconds, 0 once the timeout is due.
     */
    static constexpr uint32_t autoLockRemainingMs(uint32_t timeoutMs, uint32_t idleMs) {
        return idleMs < timeoutMs ? timeoutMs - idleMs : 0;
    }

    /**
     * \brief Minutes shown for the remaining time.
     * \param remainingMs Time left until the auto-lock.
     * \return Whole minutes rounded up; 0 below one minute (shown as "< 1").
     */
    static constexpr uint32_t minutesShown(uint32_t remainingMs) {
        return remainingMs < MS_PER_MINUTE ? 0 : (remainingMs + MS_PER_MINUTE - 1) / MS_PER_MINUTE;
    }

    /**
     * \brief Writes the auto-lock line: "<locksIn> <minutes> <minuteUnit>",
     *        "<locksIn> < 1 <minuteUnit>" for 0 minutes, or \p labels.off.
     * \param out Output buffer, always NUL-terminated.
     * \param outSize Capacity of \p out in bytes.
     * \param off Whether the auto-lock is held off.
     * \param minutes Minutes as minutesShown() returns them.
     * \param labels CP437 labels of the line.
     */
    static void formatAutoLockLine(char* out, size_t outSize, bool off, uint32_t minutes,
                                   const AutoLockLabels& labels) {
        if (off) {
            std::snprintf(out, outSize, "%s", labels.off);
        } else if (minutes == 0) {
            std::snprintf(out, outSize, "%s < 1 %s", labels.locksIn, labels.minuteUnit);
        } else {
            std::snprintf(out, outSize, "%s %lu %s", labels.locksIn,
                          static_cast<unsigned long>(minutes), labels.minuteUnit);
        }
    }

    /** \brief Sets the lock screen whose status bar this view draws. */
    void setStatusBarSource(LockScreenView* lockScreen) { statusBar_ = lockScreen; }

    /** \brief Sets the action of Y. */
    void setOnOpenMenu(Action action) { onOpenMenu_ = action; }

    /**
     * \brief Updates the auto-lock state; the view redraws only when the shown
     *        text changes, so the countdown redraws once per shown minute.
     * \param off Whether the auto-lock is held off.
     * \param remainingMs Time left until the auto-lock.
     * \param usbKeptUnlocked Whether the USB keep-unlocked mode is active.
     */
    void setAutoLock(bool off, uint32_t remainingMs, bool usbKeptUnlocked) {
        const uint32_t minutes = off ? 0 : minutesShown(remainingMs);
        if (off == autoLockOff_ && minutes == minutes_ && usbKeptUnlocked == usbKeptUnlocked_) return;
        autoLockOff_ = off;
        minutes_ = minutes;
        usbKeptUnlocked_ = usbKeptUnlocked;
        dirty_ = true;
    }

    /** \brief Whether the padlock animation shows an intermediate frame. */
    bool padlockAnimating() const { return animation_.running(); }

    void onEnter(void* context) override {
        ViewBase::onEnter(context);
        if (!FrameSequencer::allowed(hal::getDisplayInstance(), ViewStack::instance().hasModal())) return;
        LockImage::refresh();
        const FrameSet& custom = LockImage::frames();
        customFrames_ = custom.count > 0;
        if (customFrames_) {
            animation_.start(custom, static_cast<uint8_t>(custom.count - 1), custom.count, true);
        } else {
            PadlockAnimation::start(animation_, PadlockAnimation::Direction::UNLOCK);
        }
    }

    void onExit() override {
        animation_.stop();
        ViewBase::onExit();
    }

    void onPause() override {
        finishPadlock();
        ViewBase::onPause();
    }

    void onTick(uint32_t nowMs) override {
        if (animation_.advance(nowMs, !dirty_, FINAL_REFRESH)) dirty_ = true;
    }

    InputResult onKey(char key) override {
        if (key == KEY_NO) return InputResult::REQUEST_POP;
        if (key == KEY_YES) {
            animation_.stop();
            if (onOpenMenu_) onOpenMenu_();
            return InputResult::CONSUMED;
        }
        finishPadlock();
        return InputResult::CONSUMED;
    }

    InputResult onLongPress(char key) override {
        (void)key;
        finishPadlock();
        return InputResult::IGNORED;
    }

    /** \brief The entering animation keeps its intermediate frames light. */
    hal::RefreshMode preferredEnterRefresh() const override {
        return animation_.running() ? hal::RefreshMode::PARTIAL_LIGHT : hal::RefreshMode::PARTIAL;
    }

    void render(bool partial) override;
    const char* getFooterHint() const override;
    const char* getName() const override { return "UnlockedView"; }
    // Clock, icon and minute updates are tiny; keep them pure partials.
    bool prefersLightRefresh() const override { return true; }
#if FEATURE_AGENT_DEBUG
    void describe(core::JsonWriter& w) const override;
#endif

private:
    static constexpr size_t LINE_LEN = 64;
    /// Refresh of the final animation frame, the open padlock.
    static constexpr hal::RefreshMode FINAL_REFRESH = hal::RefreshMode::PARTIAL;

    /** \brief Shows the final animation frame at once if the animation runs. */
    void finishPadlock() {
        if (animation_.finish(FINAL_REFRESH)) dirty_ = true;
    }

    /** \brief Writes the shown auto-lock line in the current language. */
    void autoLockLine(char* out, size_t outSize) const;

    LockScreenView* statusBar_ = nullptr;
    Action onOpenMenu_ = nullptr;
    bool autoLockOff_ = false;
    uint32_t minutes_ = 0;
    bool usbKeptUnlocked_ = false;
    FrameSequencer animation_;
    bool customFrames_ = false;  ///< animation_ plays LockImage::frames().
};

} // namespace cdc::ui
