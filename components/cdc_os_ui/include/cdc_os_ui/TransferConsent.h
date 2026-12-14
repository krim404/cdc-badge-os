/**
 * \file
 * \brief Text of the consent prompt for an incoming badge-to-badge transfer.
 */

#pragma once

#include "cdc_core/Cp437.h"
#include "cdc_msg/MessageTypes.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace cdc::ui {

/**
 * \brief Writes the consent prompt text: the offered type on the first line,
 *        the size on the second, \p fromLabel and the sender name on the third.
 *
 * The sender name comes from the peer: it is reduced to one line of display
 * text (\ref cdc::core::cp437::displaySafe) and shown as `?` when nothing is
 * left. \p fromLabel is inserted as text, never used as a format.
 * \param out Output buffer, always NUL-terminated.
 * \param outSize Capacity of \p out in bytes.
 * \param what CP437 name of the offered type.
 * \param size Payload size in bytes.
 * \param fromLabel CP437 label in front of the sender name.
 * \param peerName UTF-8 sender name as received.
 */
inline void formatTransferConsent(char* out, size_t outSize, const char* what, uint32_t size,
                                  const char* fromLabel, const char* peerName)
{
    char name[msg::kNameBufSize];
    core::cp437::displaySafe(peerName, name, sizeof(name));
    std::snprintf(out, outSize, "%s\n%lu B\n%s %s", what, static_cast<unsigned long>(size),
                  fromLabel, name[0] ? name : "?");
}

}  // namespace cdc::ui
