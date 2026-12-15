/**
 * \file
 * \brief Queue of external keyboard events for the main task.
 */

#include "cdc_ui/KeyboardInput.h"

#include "esp_attr.h"

#include <new>

namespace cdc::ui {

KeyboardInput& KeyboardInput::instance() {
    EXT_RAM_BSS_ATTR alignas(KeyboardInput) static uint8_t storage[sizeof(KeyboardInput)];
    static KeyboardInput* inst = new (storage) KeyboardInput();
    return *inst;
}

bool KeyboardInput::post(const KeyboardEvent& ev) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (count_ >= QUEUE_DEPTH) return false;
    queue_[(head_ + count_) % QUEUE_DEPTH] = ev;
    ++count_;
    return true;
}

bool KeyboardInput::take(KeyboardEvent* ev) {
    if (!ev) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (count_ == 0) return false;
    *ev = queue_[head_];
    queue_[head_] = KeyboardEvent();
    head_ = static_cast<uint8_t>((head_ + 1) % QUEUE_DEPTH);
    --count_;
    return true;
}

void KeyboardInput::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& ev : queue_) ev = KeyboardEvent();
    head_ = 0;
    count_ = 0;
}

} // namespace cdc::ui
