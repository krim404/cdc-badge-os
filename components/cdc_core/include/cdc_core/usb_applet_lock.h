/*
 * Lock rule for the credential applets a USB host reaches: the CCID applets
 * (OpenPGP, PIV, OATH), the OTP-HID challenge-response responder and the
 * badge-PIN step of a FIDO2 approval.
 */

#pragma once

#include <stdbool.h>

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

#ifdef __cplusplus
}
#endif
