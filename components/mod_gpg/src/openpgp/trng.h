/**
 * \brief Random source for OpenPGP key generation: the secure-element TRNG.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <mbedtls/entropy.h>
#include "cdc_hal/ISecureElement.h"

/**
 * \brief mbedTLS random callback that draws only from the secure-element TRNG
 *        (ISecureElement::getRandomStrict), never from a software source.
 * \return 0, or MBEDTLS_ERR_ENTROPY_SOURCE_FAILED when the TRNG cannot deliver.
 */
static inline int gpg_trng_random(void*, unsigned char* out, size_t len) {
    if (len == 0) return 0;
    cdc::hal::ISecureElement* se = cdc::hal::getSecureElementInstance();
    if (!se || len > UINT16_MAX || !se->getRandomStrict(out, static_cast<uint16_t>(len))) {
        return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
    }
    return 0;
}
