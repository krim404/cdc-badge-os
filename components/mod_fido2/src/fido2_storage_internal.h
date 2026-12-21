/**
 * \file
 * \brief Module-internal storage functions of mod_fido2; not for other components.
 */

#pragma once
#include <stdint.h>
#include <stdbool.h>

/**
 * Sign a message with the credential key in raw form: the 64-byte EdDSA
 * signature, or ECDSA P-256 R || S (TROPIC01 hashes with SHA-256 internally).
 * Callers: fido2_storage_sign() and the SSH key source of Fido2Module, which
 * sign only authenticator data they built.
 *
 * @param slot Logical slot index
 * @param msg Raw message to sign (NOT a pre-computed hash!)
 * @param msg_len Length of message
 * @param signature Output signature, FIDO2_SIG_SIZE bytes
 * @return true on success
 */
bool fido2_storage_sign_raw(uint8_t slot, const uint8_t *msg, uint16_t msg_len,
                            uint8_t *signature);
