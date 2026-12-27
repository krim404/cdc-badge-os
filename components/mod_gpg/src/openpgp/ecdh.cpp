/**
 * ECDH P-256 Implementation for OpenPGP PSO:DECIPHER
 *
 * SECURITY NOTE:
 * The TROPIC01 secure element does NOT support native ECDH operations.
 * This module provides software-based ECDH (cdc_core/Crypto.h) with the private
 * key temporarily loaded from encrypted R-Memory storage.
 */

#include "ecdh.h"
#include "trng.h"
#include "cdc_core/Crypto.h"

namespace crypto = cdc::crypto;

/**
 * \brief Securely clears sensitive memory using platform zeroize.
 * \param ptr Memory region start.
 * \param size Number of bytes to clear.
 */
void ecdh_secure_clear(void* ptr, size_t size) {
    crypto::wipe(ptr, size);
}

/**
 * \brief Computes ECDH shared secret on P-256 using local private key and peer public key.
 * \param privkey In/out private key buffer (cleared on completion/failure).
 * \param peer_pubkey Peer uncompressed public key (`0x04 || X || Y`).
 * \param shared_out Output 32-byte shared secret (`X` coordinate).
 * \return `true` if shared secret derivation succeeded.
 */
bool ecdh_p256_compute_shared_secret(
    uint8_t* privkey,
    const uint8_t* peer_pubkey,
    uint8_t* shared_out
) {
    if (!privkey || !peer_pubkey || !shared_out) {
        return false;
    }

    const bool success = crypto::p256Ecdh(privkey, peer_pubkey, shared_out);

    // ALWAYS clear the private key from caller's buffer
    ecdh_secure_clear(privkey, crypto::P256_SCALAR_LEN);

    return success;
}

bool ecdh_p256_generate_keypair(uint8_t* privkey_out, uint8_t* pubkey_out) {
    if (!privkey_out || !pubkey_out) {
        return false;
    }

    const bool success = crypto::p256Generate(gpg_trng_random, privkey_out, pubkey_out);
    if (!success) {
        ecdh_secure_clear(privkey_out, crypto::P256_SCALAR_LEN);
        ecdh_secure_clear(pubkey_out, crypto::P256_POINT_LEN);
    }
    return success;
}

bool ecdh_p256_derive_pubkey(const uint8_t* privkey, uint8_t* pubkey_out) {
    return privkey && pubkey_out && crypto::p256PublicKey(privkey, pubkey_out);
}
