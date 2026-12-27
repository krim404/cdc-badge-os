/**
 * \brief Random source for OpenPGP key generation: the secure-element TRNG.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>
#include "cdc_hal/ISecureElement.h"

/**
 * \brief Fills \p len bytes from the secure-element TRNG
 *        (ISecureElement::getRandomStrict), never from a software source.
 * \return `false` when the TRNG cannot deliver.
 */
static inline bool gpg_trng_random(uint8_t* out, size_t len) {
    if (len == 0) return true;
    cdc::hal::ISecureElement* se = cdc::hal::getSecureElementInstance();
    return se && len <= UINT16_MAX && se->getRandomStrict(out, static_cast<uint16_t>(len));
}
