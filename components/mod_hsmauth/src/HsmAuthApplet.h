/**
 * \file HsmAuthApplet.h
 * \brief YubiHSM Auth applet: long-term credentials for a YubiHSM 2, from
 *        which it calculates the session keys of a secure channel to the HSM.
 *
 * Credentials are one AES-128 key pair (algorithm 38) or one P-256 key
 * (algorithm 39), each with a label, a 16-byte password and a touch flag. They
 * lie sealed in the key store and never leave it. The management key guards
 * adding and deleting. A wrong management key or credential password uses up
 * one of 8 attempts, counted in the key store before the comparison. After
 * the last one a credential is deleted and the management key stays blocked
 * until RESET.
 *
 * While the applets are locked, RESET is refused, and every command that takes
 * the management key as long as that is the public factory key.
 */
#pragma once

#include "cdc_scard/applet.h"

#include <cstddef>
#include <cstdint>

namespace cdc::mod_hsmauth {

inline constexpr size_t LABEL_MAX = 64;
inline constexpr size_t CREDENTIALS_MAX = 32;

/** \brief What a confirmation on the badge is for. */
enum class Confirm : uint8_t {
    USE,    ///< CALCULATE with a credential that asks for a touch.
    RESET,  ///< RESET of the application.
};

/**
 * \brief Asks the user on the badge and waits for the answer.
 * \param label Label of the credential, empty for RESET.
 * \return `true` when the user confirmed.
 */
using ConfirmFn = bool (*)(Confirm reason, const char* label);

/** \brief Applet descriptor for scard_register_applet(). \p confirm serves its prompts. */
const scard_applet_t* applet(ConfirmFn confirm);

/** \brief Erases every credential and restores the factory management key. */
bool reset();

}  // namespace cdc::mod_hsmauth
