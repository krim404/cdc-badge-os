/*
 * Lock rule for the credential applets a USB host reaches: the CCID applets
 * (OpenPGP, PIV, OATH), the OTP-HID challenge-response responder, the
 * badge-PIN step of a FIDO2 approval and silent FIDO2 assertions.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * \brief Returns whether the USB credential applets are locked.
 *
 * While locked they refuse every command that writes, deletes or uses a
 * stored secret or private key; reads of public card data stay available.
 * Single decision point for that rule: locked while the badge is locked
 * (ModuleRegistry::isLocked()) and the USB keep-unlocked mode
 * (UsbKeepUnlocked) is not active. Safe to call from any task.
 */
bool usb_applets_locked(void);

/**
 * \brief Number of times the USB credential applets became locked since boot
 *        (wraps): locks of the badge outside the USB keep-unlocked mode plus
 *        ends of that mode.
 *
 * Session state derived from a verified credential compares it to notice a
 * lock that passed without a command. Safe to call from any task.
 */
uint32_t usb_applets_lock_count(void);

#ifdef __cplusplus
}
#endif
