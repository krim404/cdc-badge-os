/**
 * \file
 * \brief Shell commands of the agent build that need no `AUTH` while the
 *        badge has no PIN.
 *
 * Included only by the agent build (`FEATURE_AGENT_DEBUG`). A badge that is
 * not provisioned holds no secrets; there `DBG` lets the agent set the first
 * PIN by key presses and `BOOTLOADER` reaches the ROM download mode. Once a
 * PIN is set, both need an authenticated session again.
 */

#pragma once

#include <strings.h>

namespace cdc::serial {

/**
 * \brief Returns whether a command runs without a shell session.
 * \param cmd Command name, the first word of the line.
 * \param pinSet Whether the badge has a PIN (`PinManager::isPinSet()`).
 * \return `true` for `DBG` and `BOOTLOADER` on a badge without a PIN.
 */
inline bool agentAuthWaived(const char* cmd, bool pinSet) {
    return !pinSet && (strcasecmp(cmd, "DBG") == 0 || strcasecmp(cmd, "BOOTLOADER") == 0);
}

}  // namespace cdc::serial
