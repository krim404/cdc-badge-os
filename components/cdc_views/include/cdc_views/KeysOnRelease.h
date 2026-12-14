#pragma once

#include "cdc_hal/IKeypad.h"

namespace cdc::ui {

/**
 * \brief Makes the keypad report short presses on release for the active
 *        view, so that holding a key yields only its long press.
 * \param enabled `true` for presses on release, `false` for presses on key-down.
 */
inline void setViewKeysOnRelease(bool enabled) {
    if (auto* kp = hal::getKeypadInstance()) {
        kp->setDeferShortPress(hal::IKeypad::DEFER_SRC_VIEW, enabled);
    }
}

} // namespace cdc::ui
