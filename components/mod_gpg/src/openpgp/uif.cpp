/**
 * \brief OpenPGP user interaction flag: values, DO codec and change rules.
 */

#include "mod_gpg/openpgp/uif.h"

static constexpr uint16_t UIF_SW_OK = 0x9000;
static constexpr uint16_t UIF_SW_WRONG_LENGTH = 0x6700;
static constexpr uint16_t UIF_SW_WRONG_DATA = 0x6A80;

/** \brief How often a mode asks: 0 never, 1 cached, 2 every operation. */
static int uif_rank(uint8_t mode) {
    switch (mode) {
        case UIF_OFF:          return 0;
        case UIF_CACHED:
        case UIF_CACHED_FIXED: return 1;
        default:               return 2;
    }
}

bool uif_valid(uint8_t mode) {
    return mode <= UIF_CACHED_FIXED;
}

bool uif_fixed(uint8_t mode) {
    return mode == UIF_FIXED || mode == UIF_CACHED_FIXED;
}

bool uif_cached(uint8_t mode) {
    return mode == UIF_CACHED || mode == UIF_CACHED_FIXED;
}

bool uif_requires_touch(uint8_t mode) {
    return uif_valid(mode) && mode != UIF_OFF;
}

uif_change_t uif_change(uint8_t current, uint8_t next) {
    if (!uif_valid(next)) return UIF_CHANGE_INVALID;
    if (uif_fixed(current)) return UIF_CHANGE_FIXED;
    return uif_rank(next) < uif_rank(current) ? UIF_CHANGE_LOWERS : UIF_CHANGE_OK;
}

uint16_t uif_parse_do(const uint8_t *data, size_t len, uint8_t *mode) {
    if (len != UIF_DO_LEN) return UIF_SW_WRONG_LENGTH;
    if (!uif_valid(data[0]) || data[1] != UIF_FEATURE_BUTTON) return UIF_SW_WRONG_DATA;
    *mode = data[0];
    return UIF_SW_OK;
}

void uif_build_do(uint8_t mode, uint8_t out[UIF_DO_LEN]) {
    out[0] = mode;
    out[1] = UIF_FEATURE_BUTTON;
}
