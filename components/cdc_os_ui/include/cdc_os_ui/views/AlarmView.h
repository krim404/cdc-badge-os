#pragma once

#include "cdc_os_ui/AlarmSchedule.h"
#include "cdc_ui/IView.h"
#include "cdc_views/KeyCodes.h"
#include "cdc_views/KeysOnRelease.h"

namespace cdc::ui {

/**
 * \brief Full-screen view of a ringing alarm: time and label.
 *
 * Keys:
 *   Y        = stop
 *   N        = snooze
 *   long N   = stop (system cancel, through onCancel())
 *   any other key or long press is swallowed
 *
 * The actions close the alarm; the view never pops itself, its owner removes
 * it from the stack. Short presses arrive on key release, so a long press of
 * N yields only the cancel.
 */
class AlarmView : public ViewBase {
public:
    using Action = void (*)();

    /** \brief Sets the stop (Y, long N) and snooze (N) actions. */
    void setActions(Action onStop, Action onSnooze) {
        onStop_ = onStop;
        onSnooze_ = onSnooze;
    }

    /**
     * \brief Sets the shown alarm.
     * \param hhmm Local ring time, "HH:MM".
     * \param label CP437 label, may be empty.
     */
    void setAlarm(const char* hhmm, const char* label);

    void onEnter(void* context) override {
        ViewBase::onEnter(context);
        setViewKeysOnRelease(true);
    }
    void onResume() override {
        ViewBase::onResume();
        setViewKeysOnRelease(true);
    }
    void onPause() override {
        ViewBase::onPause();
        setViewKeysOnRelease(false);
    }
    void onExit() override {
        ViewBase::onExit();
        setViewKeysOnRelease(false);
    }

    InputResult onKey(char key) override {
        if (key == KEY_YES) run(onStop_);
        if (key == KEY_NO) run(onSnooze_);
        return InputResult::CONSUMED;
    }
    InputResult onLongPress(char key) override {
        (void)key;
        return InputResult::CONSUMED;
    }
    InputResult onCancel() override {
        run(onStop_);
        return InputResult::CONSUMED;
    }

    void render(bool partial) override;
    const char* getFooterHint() const override;
    const char* getName() const override { return "AlarmView"; }

private:
    static constexpr size_t TIME_LEN = 5;  ///< "HH:MM"

    static void run(Action action) {
        if (action) action();
    }

    Action onStop_ = nullptr;
    Action onSnooze_ = nullptr;
    char time_[TIME_LEN + 1] = {};
    char label_[ALARM_LABEL_MAX + 1] = {};
};

} // namespace cdc::ui
