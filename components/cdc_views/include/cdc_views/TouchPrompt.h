/*
 * Main-task side of a TouchConfirm: shows the waiting request as a modal
 * ConfirmView (Y confirms, N declines) and removes it once the worker no
 * longer waits. Modals take keys on the lock screen too, so the prompt is
 * answerable while the badge is locked.
 */

#pragma once
#include <cstddef>

#include "cdc_views/ConfirmView.h"
#include "cdc_views/TouchConfirm.h"

namespace cdc::ui {

class TouchPrompt {
public:
    // Room for a translated prompt with its parameters filled in.
    static constexpr size_t kMessageMax = ConfirmView::MAX_MSG_LEN;

    /** \brief Writes the prompt text of `request` to `out` and returns its icon. */
    using FormatFn = ConfirmView::Icon (*)(const TouchConfirm::Request& request, char* out,
                                           size_t outLen);

    TouchPrompt(TouchConfirm& touch, FormatFn format) : touch_(touch), format_(format) {}

    /**
     * \brief Main task, every tick: drops a stale prompt, shows a new request.
     *        A request the view stack does not show yet (a PIN entry or
     *        another exclusive prompt is open) is shown on a later tick while
     *        it still waits.
     */
    void tick();

    /** \brief Main task: removes a shown prompt (the request then times out). */
    void hide();

private:
    static void onConfirm(void* self);
    static void onCancel(void* self);
    void answer(bool confirmed);

    TouchConfirm& touch_;
    FormatFn format_;
    ConfirmView view_;
    uint32_t id_ = 0;
    bool pending_ = false;  ///< Request taken, prompt not on screen yet
    bool shown_ = false;
};

} // namespace cdc::ui
