#pragma once

#include "cdc_core/IKeyboardProvider.h"

namespace cdc::ui {

/**
 * Shows the list of hosts when the user has to choose the one to type into
 * (core::IKeyboardProvider::typingHosts()).
 * \param onChosen Called once a host is chosen, with the list closed; types
 *        the text the caller still holds. Not called when the list is left.
 * \param userData Passed to \p onChosen
 * \return false if there is nothing to choose; the caller types right away
 */
bool chooseTypingHost(const core::IKeyboardProvider& kb, void (*onChosen)(void*), void* userData = nullptr);

/**
 * Footer hint of a view that types.
 * \param plainKey String for a keyboard without a known single host
 * \param hostKey String with one %s for the address of the host that receives the text
 * \return Hint, valid until the next call
 */
const char* typeHint(const core::IKeyboardProvider& kb, const char* plainKey, const char* hostKey);

} // namespace cdc::ui
