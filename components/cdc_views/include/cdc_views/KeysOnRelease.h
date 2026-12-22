#pragma once

#include "cdc_hal/IKeypad.h"

namespace cdc::ui {

/**
 * \brief Makes the keypad report short presses on release for the active
 *        view, so that holding a key yields only its long press.
 * \param enabled `true` for presses on release, `false` for presses on key-down.
 * \param source Requester, a hal::IKeypad::DEFER_SRC_* bit; a modal uses its own
 *        bit so that it never clears the request of the view below it.
 */
inline void setViewKeysOnRelease(bool enabled, uint32_t source = hal::IKeypad::DEFER_SRC_VIEW) {
    if (auto* kp = hal::getKeypadInstance()) {
        kp->setDeferShortPress(source, enabled);
    }
}

} // namespace cdc::ui
