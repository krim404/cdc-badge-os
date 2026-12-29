/**
 * \file scp.h
 * \brief Secure channel of the applet dispatcher: SCP03 (GlobalPlatform
 *        Amendment D) and SCP11a, b, c (Amendment F) with AES-128 and P-256.
 *
 * The channel lies between the dispatcher and the selected applet, which sees
 * plain commands and returns plain responses. Its keys come from the Security
 * Domain (scp_keys.h), whichever applet is selected.
 *
 * One channel at a time. The dispatcher ends it on every SELECT, card reset,
 * badge lock and change of the applet; a command whose MAC, padding, chaining
 * or length is wrong ends it here. Session keys are wiped with it.
 *
 * All functions run on the CCID worker under the dispatcher lock.
 */
#pragma once

#include "cdc_scard/apdu.h"

#include <cstddef>
#include <cstdint>

namespace cdc::scard::scp {

/** \brief CLA of secure messaging: bit 04 on class 00 or 80, chaining allowed. */
constexpr bool isSecured(uint8_t cla) { return (cla & ~0x90) == 0x04; }

/** \brief Whether a command belongs to the establishment of a channel. */
bool isHandshake(const apdu_t& a);

/**
 * \brief Runs one command of the handshake: INITIALIZE UPDATE, EXTERNAL
 *        AUTHENTICATE, PERFORM SECURITY OPERATION with a host certificate, or
 *        the SCP11 key agreement. An open channel has to be ended before.
 *
 * open() is true afterwards when the command established the channel.
 * \return Response length including the status word.
 */
int handshake(const apdu_t& a, uint8_t* resp, size_t respMax);

/** \brief Drops a handshake that another command interrupts. */
void abandonHandshake();

/** \brief A channel is established. */
bool open();
/** \brief The host proved a key: SCP03 or SCP11a. Only then may it change the Security Domain. */
bool hostAuthenticated();
/** \brief Data encryption key of the session for keys the host sends. */
const uint8_t* dataKey();

/** \brief Ends the channel or handshake and wipes keys, buffered commands and responses. */
void end();

enum class Unwrapped : uint8_t {
    Ready,    ///< The plain command is in \ref Command.
    Partial,  ///< A block of a command chain; the host continues.
    Failed,   ///< The channel has ended.
};

/** \brief A command after its MAC was verified and its data decrypted. */
struct Command {
    const uint8_t* bytes;  ///< The plain APDU, valid until wrap() or end().
    size_t len;
    apdu_t apdu;           ///< The same, parsed.
};

/** \brief Takes a secured command (isSecured()) of an open channel. */
Unwrapped unwrap(const apdu_t& a, Command* out);

/// Room for the complete plain response of an applet with its status word.
inline constexpr size_t RESPONSE_MAX = 16 * 1024;
/** \brief Buffer of RESPONSE_MAX bytes the applet's response is collected in. */
uint8_t* responseBuffer();

/**
 * \brief Protects the response in responseBuffer() and sends its first part.
 * \param len Length with the status word.
 * \param le Le of the secured command.
 */
int wrap(size_t len, uint32_t le, uint8_t* resp, size_t respMax);

/** \brief Part of a protected response waits for GET RESPONSE. */
bool responsePending();
/** \brief Answers the unprotected GET RESPONSE of the host. */
int nextResponse(const apdu_t& a, uint8_t* resp, size_t respMax);

}  // namespace cdc::scard::scp
