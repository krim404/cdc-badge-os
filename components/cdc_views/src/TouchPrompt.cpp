#include "cdc_views/TouchPrompt.h"

#include "cdc_ui/ViewStack.h"

namespace cdc::ui {

void TouchPrompt::onConfirm(void* self) { static_cast<TouchPrompt*>(self)->answer(true); }
void TouchPrompt::onCancel(void* self) { static_cast<TouchPrompt*>(self)->answer(false); }

void TouchPrompt::answer(bool confirmed) {
    pending_ = false;
    shown_ = false;
    touch_.answer(id_, confirmed);
}

void TouchPrompt::hide() {
    pending_ = false;
    if (!shown_) return;
    shown_ = false;
    ViewStack::instance().removeModal(&view_);
    ViewStack::instance().render();
}

void TouchPrompt::tick() {
    if (shown_ && !touch_.isWaiting(id_)) hide();
    if (pending_ && !touch_.isWaiting(id_)) pending_ = false;
    TouchConfirm::Request request;
    if (touch_.takeRequest(&request)) {
        char message[kMessageMax];
        const ConfirmView::Icon icon = format_(request, message, sizeof(message));
        id_ = request.id;
        view_.init(message, icon);
        view_.setOnConfirm(onConfirm, this);
        view_.setOnCancel(onCancel, this);
        pending_ = true;
    }
    if (!pending_) return;
    auto& stack = ViewStack::instance();
    stack.showModal(&view_);
    if (!stack.isModalShown(&view_)) return;
    pending_ = false;
    shown_ = true;
    stack.render();
}

} // namespace cdc::ui
