/**
 * \file MsgTypePolicy.h
 * \brief Which message-transfer MIME types a plugin may send and receive.
 *
 * Header-only and free of ESP-IDF dependencies so the host tests use the
 * real policy.
 */
#pragma once

#include <strings.h>

#include <string>
#include <vector>

namespace cdc::plugin_manager {

/// MIME types served by firmware modules (vCard, GPG keys and signatures).
/// Plugins never send or receive them, even when their manifest lists them.
inline constexpr const char* SYSTEM_MSG_TYPES[] = {
    "text/vcard",
    "application/pgp-keys",
    "application/pgp-signature",
};

/// \return true if \p mime is a firmware-owned message type. MIME types
///         compare case-insensitively (RFC 2045, section 5.1).
inline bool isSystemMsgType(const char* mime)
{
    if (!mime) return false;
    for (const char* t : SYSTEM_MSG_TYPES) {
        if (strcasecmp(t, mime) == 0) return true;
    }
    return false;
}

/// \return true if a plugin whose manifest declares \p declared
///         (`message_types`) may register a handler for and send \p mime:
///         the type is declared and not firmware-owned.
inline bool pluginMsgTypeAllowed(const std::vector<std::string>& declared, const char* mime)
{
    if (!mime || !mime[0] || isSystemMsgType(mime)) return false;
    for (const auto& t : declared) {
        if (t == mime) return true;
    }
    return false;
}

}  // namespace cdc::plugin_manager
