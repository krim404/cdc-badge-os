/**
 * \brief ISO/IEC 7816-4 response chaining (61xx and GET RESPONSE) for applets.
 */

#include "cdc_scard/resp_chain.h"

#include <mbedtls/platform_util.h>
#include <string.h>

static constexpr uint16_t SW_OK = 0x9000;
static constexpr uint16_t SW_MORE_DATA = 0x6100;  // SW2: remaining bytes, 00 for 256 or more
static constexpr uint16_t SW_CONDITIONS_NOT_SATISFIED = 0x6985;
static constexpr uint16_t SW_INCORRECT_P1P2 = 0x6A86;
// Ne of a short APDU whose Le byte is absent or 00.
static constexpr size_t SHORT_NE_MAX = 256;
static constexpr size_t SW_LEN = 2;
static constexpr size_t SW2_MAX = 0xFF;

static size_t window_of(uint32_t le, size_t resp_max) {
    size_t window = (le == 0) ? SHORT_NE_MAX : le;
    return (window > resp_max - SW_LEN) ? resp_max - SW_LEN : window;
}

static int finish(uint8_t *resp, size_t data_len, uint16_t sw) {
    resp[data_len] = static_cast<uint8_t>(sw >> 8);
    resp[data_len + 1] = static_cast<uint8_t>(sw);
    return static_cast<int>(data_len + SW_LEN);
}

// SW 61xx for `remaining` bytes still pending.
static uint16_t more_data(size_t remaining) {
    return static_cast<uint16_t>(SW_MORE_DATA | (remaining > SW2_MAX ? 0 : remaining));
}

void resp_chain_clear(resp_chain_t *chain) {
    mbedtls_platform_zeroize(chain->buf, chain->len);
    chain->len = 0;
    chain->pos = 0;
}

int resp_chain_emit(resp_chain_t *chain, size_t len, uint32_t le,
                    uint8_t *resp, size_t resp_max) {
    const size_t window = window_of(le, resp_max);
    if (len <= window) {
        memcpy(resp, chain->buf, len);
        chain->len = len;
        resp_chain_clear(chain);
        return finish(resp, len, SW_OK);
    }
    memcpy(resp, chain->buf, window);
    mbedtls_platform_zeroize(chain->buf, window);
    chain->len = len;
    chain->pos = window;
    return finish(resp, window, more_data(len - window));
}

int resp_chain_get_response(resp_chain_t *chain, const apdu_t *apdu,
                            uint8_t *resp, size_t resp_max) {
    if (apdu->p1 != 0 || apdu->p2 != 0) {
        return finish(resp, 0, SW_INCORRECT_P1P2);
    }
    if (chain->pos >= chain->len) {
        return finish(resp, 0, SW_CONDITIONS_NOT_SATISFIED);
    }
    size_t part = window_of(apdu->le, resp_max);
    const size_t remaining = chain->len - chain->pos;
    if (part > remaining) part = remaining;
    memcpy(resp, chain->buf + chain->pos, part);
    mbedtls_platform_zeroize(chain->buf + chain->pos, part);
    chain->pos += part;
    if (chain->pos < chain->len) {
        return finish(resp, part, more_data(chain->len - chain->pos));
    }
    resp_chain_clear(chain);
    return finish(resp, part, SW_OK);
}
