#include "cdc_views/TouchPrompt.h"

#include "cdc_ui/ViewStack.h"

namespace cdc::ui {

void TouchPrompt::onConfirm(void* self) { static_cast<TouchPrompt*>(self)->answer(true); }
void TouchPrompt::onCancel(void* self) { static_cast<TouchPrompt*>(self)->answer(false); }

void TouchPrompt::answer(bool confirmed) {
    shown_ = false;
    touch_.answer(id_, confirmed);
}

void TouchPrompt::hide() {
    if (!shown_) return;
    shown_ = false;
    ViewStack::instance().removeModal(&view_);
    ViewStack::instance().render();
}

void TouchPrompt::tick() {
    if (shown_ && !touch_.isWaiting(id_)) hide();
    TouchConfirm::Request request;
    if (!touch_.takeRequest(&request)) return;

    char message[kMessageMax];
    const ConfirmView::Icon icon = format_(request, message, sizeof(message));
    id_ = request.id;
    shown_ = true;
    view_.init(message, icon);
    view_.setOnConfirm(onConfirm, this);
    view_.setOnCancel(onCancel, this);
    ViewStack::instance().showModal(&view_);
    ViewStack::instance().render();
}

} // namespace cdc::ui
