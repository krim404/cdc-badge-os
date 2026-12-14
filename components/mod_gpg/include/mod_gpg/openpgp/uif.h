/**
 * \brief OpenPGP user interaction flag (UIF, OpenPGP Smart Card Application
 *        3.4.1 §4.4.3.6): values, DO codec and change rules.
 *
 * DOs D6 (PSO:CDS, SIG key), D7 (PSO:DECIPHER, DEC key) and D8 (INTERNAL
 * AUTHENTICATE, AUT key) hold two bytes: the mode, then the general feature
 * the confirmation uses (DO 7F74, 20 = button). With the flag set the
 * operation runs only after a key press on the badge; an operation the user
 * does not confirm (declined, timeout) answers 6600.
 *
 * Modes: 00 off, 01 on, 02 on and permanent; 03 cached and 04 cached and
 * permanent are the caching modes the specification reserves for Yubico. A
 * permanent mode can not be changed with PUT DATA, only by a factory reset.
 * D9 (attestation key) does not exist: the card has no attestation key.
 */

#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UIF_OFF          0x00
#define UIF_ON           0x01
#define UIF_FIXED        0x02  /**< On, permanent. */
#define UIF_CACHED       0x03  /**< One touch covers the key's operations for TouchConfirm::kCacheMs. */
#define UIF_CACHED_FIXED 0x04  /**< Cached, permanent. */

/** \brief Second DO byte: the badge confirms with a button (DO 7F74 b6). */
#define UIF_FEATURE_BUTTON 0x20
/** \brief Length of DO D6, D7 and D8. */
#define UIF_DO_LEN 2

/** \brief Status word of an operation the user did not confirm. */
#define UIF_SW_NOT_CONFIRMED 0x6600

/** \brief Effect of replacing one UIF mode with another. */
typedef enum {
    UIF_CHANGE_OK,       /**< Asks at least as often as before. */
    UIF_CHANGE_LOWERS,   /**< Asks less often: the badge user confirms it first. */
    UIF_CHANGE_FIXED,    /**< The current mode is permanent. */
    UIF_CHANGE_INVALID,  /**< Not a UIF mode. */
} uif_change_t;

/** \brief Whether `mode` is one of the five UIF modes. */
bool uif_valid(uint8_t mode);

/** \brief Whether `mode` is permanent (02, 04). */
bool uif_fixed(uint8_t mode);

/** \brief Whether one touch covers later operations (03, 04). */
bool uif_cached(uint8_t mode);

/** \brief Whether an operation under `mode` needs a touch. */
bool uif_requires_touch(uint8_t mode);

/** \brief Effect of replacing `current` with `next`. */
uif_change_t uif_change(uint8_t current, uint8_t next);

/**
 * \brief Parses the value of a PUT DATA D6, D7 or D8.
 * \param mode Receives the mode.
 * \return 9000, 6700 for a length other than UIF_DO_LEN, 6A80 for an unknown
 *         mode or a feature byte other than UIF_FEATURE_BUTTON.
 */
uint16_t uif_parse_do(const uint8_t *data, size_t len, uint8_t *mode);

/** \brief Writes DO D6, D7 or D8 for `mode` (UIF_DO_LEN bytes). */
void uif_build_do(uint8_t mode, uint8_t out[UIF_DO_LEN]);

#ifdef __cplusplus
}
#endif
