#include "cdc_views/TouchConfirm.h"

#include <chrono>

namespace cdc::ui {

bool TouchConfirm::confirm(uint8_t reason, uint8_t keyRef, bool cached, int64_t timeoutMs) {
    std::unique_lock<std::mutex> lock(mutex_);
    const int64_t start = nowMs_();
    if (cached && touched_ && lastTouchKey_ == keyRef && start - lastTouchMs_ < kCacheMs) return true;

    request_ = {request_.id + 1, reason, keyRef};
    state_ = State::WAITING;
    shown_ = false;
    while (state_ == State::WAITING && nowMs_() - start < timeoutMs && !abort_()) {
        answered_.wait_for(lock, std::chrono::milliseconds(kPollMs));
    }
    const bool confirmed = state_ == State::CONFIRMED;
    state_ = State::IDLE;
    if (confirmed && cached) {
        touched_ = true;
        lastTouchKey_ = keyRef;
        lastTouchMs_ = nowMs_();
    }
    return confirmed;
}

void TouchConfirm::forgetTouch() {
    std::lock_guard<std::mutex> lock(mutex_);
    touched_ = false;
}

bool TouchConfirm::takeRequest(Request* out) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ != State::WAITING || shown_) return false;
    shown_ = true;
    *out = request_;
    return true;
}

bool TouchConfirm::isWaiting(uint32_t id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_ == State::WAITING && request_.id == id;
}

bool TouchConfirm::waiting() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_ == State::WAITING;
}

void TouchConfirm::answer(uint32_t id, bool confirmed) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ != State::WAITING || request_.id != id) return;
    state_ = confirmed ? State::CONFIRMED : State::DECLINED;
    answered_.notify_all();
}

} // namespace cdc::ui
