/**
 * \file scp_crypto.h
 * \brief Key derivation of GlobalPlatform SCP03 (Amendment D) and SCP11
 *        (Amendment F) with AES-128 and P-256, shared by the secure channel of
 *        the badge and the YubiHSM Auth applet, which derives the same keys for
 *        a channel to a YubiHSM 2.
 */
#pragma once

#include "cdc_core/Crypto.h"

#include <cstddef>
#include <cstdint>

namespace cdc::scard {

inline constexpr size_t SCP_KEY_LEN = 16;
inline constexpr size_t SCP_CHALLENGE_LEN = 8;
inline constexpr size_t SCP_CRYPTOGRAM_LEN = 8;
inline constexpr size_t SCP_CONTEXT_LEN = 2 * SCP_CHALLENGE_LEN;  ///< Host challenge, card challenge.

/// Key usage (C-MAC, C-DECRYPTION, R-MAC, R-ENCRYPTION), key type AES, key length.
inline constexpr uint8_t SCP11_KEY_USAGE = 0x3C;
inline constexpr uint8_t SCP11_KEY_TYPE = 0x88;
inline constexpr uint8_t SCP11_SHARED_INFO[] = {SCP11_KEY_USAGE, SCP11_KEY_TYPE, SCP_KEY_LEN};

/** \brief Session keys in the order both protocols derive them. */
struct ScpSessionKeys {
    uint8_t enc[SCP_KEY_LEN];
    uint8_t mac[SCP_KEY_LEN];
    uint8_t rmac[SCP_KEY_LEN];
};

enum class ScpCryptogram : uint8_t { Card = 0x00, Host = 0x01 };

/** \brief Random bytes of the secure element (getRandomStrict()), never of a software source. */
[[nodiscard]] bool scpRandom(uint8_t* out, size_t len);

/** \brief SCP03 session keys from the static keys and \p context. */
[[nodiscard]] bool scp03SessionKeys(const uint8_t enc[SCP_KEY_LEN], const uint8_t mac[SCP_KEY_LEN],
                                    const uint8_t context[SCP_CONTEXT_LEN], ScpSessionKeys* out);

[[nodiscard]] bool scp03Cryptogram(const uint8_t sMac[SCP_KEY_LEN], ScpCryptogram which,
                                   const uint8_t context[SCP_CONTEXT_LEN], uint8_t out[SCP_CRYPTOGRAM_LEN]);

/** \brief One side of a P-256 key agreement. */
struct Scp11Agreement {
    const uint8_t* scalar;
    const uint8_t* peer;
};

/**
 * \brief SCP11 key data from the ephemeral and the static agreement. The
 *        receipt key comes first, the session keys follow.
 */
[[nodiscard]] bool scp11KeyData(const Scp11Agreement& ephemeral, const Scp11Agreement& fixed, uint8_t* out,
                                size_t len);

}  // namespace cdc::scard
