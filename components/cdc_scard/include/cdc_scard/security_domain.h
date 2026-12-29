/*
 * Security Domain applet (AID A0 00 00 01 51 00 00 00): the keys of the
 * secure channel (applet.h), as on a YubiKey.
 *
 * Reading (key information, card recognition data, certificates, CA
 * identifiers) needs nothing. PUT KEY, GENERATE KEY, DELETE KEY and STORE DATA
 * need a channel in which the host proved a key (SCP03 or SCP11a), an unlocked
 * badge and one confirmation on it per channel. The factory SCP03 keys are
 * public, so a channel opened with them proves nothing; the confirmation is
 * what protects the keys then.
 *
 * The protocol has no reset command: a host blocks every key with failed
 * handshakes, and the last blocked key brings the factory keys back. Failed
 * handshakes are counted only while this applet is selected and only until it
 * is deselected. The first key to reach the limit asks for the reset on the
 * unlocked badge; without a yes nothing is blocked and the host gets 6985. So
 * no host can lock the keys or erase them on its own.
 */

#pragma once
#include <stdbool.h>

#include "cdc_scard/applet.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SCARD_SD_CHANGE_KEYS,  // the host of this channel changes keys
    SCARD_SD_RESET,        // all keys are erased, the factory keys return
} scard_sd_confirm_t;

// Sets the function that asks the user. It returns true when the badge is
// unlocked and the user confirmed. It runs on the CCID worker under the
// dispatcher lock. Without one every change and reset is refused.
void scard_sd_init(bool (*confirm)(scard_sd_confirm_t what));

// Applet descriptor for scard_register_applet().
const scard_applet_t *scard_sd_applet(void);

#ifdef __cplusplus
}
#endif
