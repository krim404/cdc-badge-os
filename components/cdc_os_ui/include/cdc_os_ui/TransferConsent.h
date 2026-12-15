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
#include <cstring>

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

/**
 * \brief Writes the consent prompt text of a known badge: as
 *        formatTransferConsent() with the stored name, and on a fourth line
 *        \p nowLabel and the name of the offer when it differs from the
 *        stored name.
 *
 * Both names come from peers and are reduced like the sender name of
 * formatTransferConsent(); the labels are inserted as text.
 * \param storedName UTF-8 name stored for the known badge.
 * \param nowLabel CP437 label in front of the name of the offer.
 * \param offerName UTF-8 sender name as received in the offer.
 */
inline void formatKnownTransferConsent(char* out, size_t outSize, const char* what, uint32_t size,
                                       const char* fromLabel, const char* storedName,
                                       const char* nowLabel, const char* offerName)
{
    formatTransferConsent(out, outSize, what, size, fromLabel, storedName);
    char stored[msg::kNameBufSize];
    char offered[msg::kNameBufSize];
    core::cp437::displaySafe(storedName, stored, sizeof(stored));
    core::cp437::displaySafe(offerName, offered, sizeof(offered));
    if (offered[0] == '\0' || std::strcmp(stored, offered) == 0) return;
    const size_t used = std::strlen(out);
    if (used + 1 >= outSize) return;
    std::snprintf(out + used, outSize - used, "\n%s %s", nowLabel, offered);
}

/**
 * \brief Writes the notice of a received transfer: \p what on the first line,
 *        \p fromLabel and the sender name on the second and \p hint, when
 *        given, on the third.
 *
 * The first two lines are cut so the text fits \p outSize with the hint
 * whole. The sender name is reduced like in formatTransferConsent().
 * \param out Output buffer, always NUL-terminated.
 * \param outSize Capacity of \p out in bytes.
 * \param what CP437 name of the received type.
 * \param fromLabel CP437 label in front of the sender name.
 * \param peerName UTF-8 sender name.
 * \param hint CP437 key hint, or nullptr for none.
 */
inline void formatReceivedNotice(char* out, size_t outSize, const char* what,
                                 const char* fromLabel, const char* peerName, const char* hint)
{
    if (!out || outSize == 0) return;
    char name[msg::kNameBufSize];
    core::cp437::displaySafe(peerName, name, sizeof(name));
    char from[2 * msg::kNameBufSize];
    std::snprintf(from, sizeof(from), "%s %s", fromLabel, name[0] ? name : "?");
    const size_t hintLen = hint ? std::strlen(hint) : 0;
    const size_t breaks = hint ? 2 : 1;
    const size_t room = outSize - 1;
    const size_t budget = room > hintLen + breaks ? room - hintLen - breaks : 0;
    const size_t whatLen = std::strlen(what);
    const size_t fromLen = std::strlen(from);
    const size_t fromWant = fromLen < budget / 2 ? fromLen : budget / 2;
    const size_t whatMax = whatLen < budget - fromWant ? whatLen : budget - fromWant;
    const size_t fromMax = budget - whatMax;
    std::snprintf(out, outSize, "%.*s\n%.*s%s%s", static_cast<int>(whatMax), what,
                  static_cast<int>(fromMax), from, hint ? "\n" : "", hint ? hint : "");
}

}  // namespace cdc::ui
