#pragma once

#include "cdc_ui/ViewStack.h"

#include <utility>

namespace cdc::ui {

/**
 * \brief Gives the single shared instance of a viewer new content and shows it.
 *
 * Any task may call it. \p next is prepared without a lock; the swap and the
 * push happen under the stack mutex, so they never overlap a render, a key or
 * onExit() of the shown instance.
 * \param shared The shared instance; taken off the stack first if it is on it.
 * \param next Prepared content.
 * \return false if the stack refused the view; it then holds no content.
 */
template <typename View>
bool showShared(View& shared, View&& next) {
    ViewStack& stack = ViewStack::instance();
    ViewStack::Guard guard(ViewStack::Guard::WAIT_FOREVER);
    stack.remove(&shared);
    shared = std::move(next);
    stack.push(&shared);
    if (stack.contains(&shared)) return true;
    shared.onExit();
    return false;
}

} // namespace cdc::ui
