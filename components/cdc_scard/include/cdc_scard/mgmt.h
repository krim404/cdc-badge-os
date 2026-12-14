/*
 * Read-only Yubico management applet (AID A0 00 00 05 27 47 11 17).
 *
 * yubikit and ykman read the device description from this applet: SELECT
 * answers the firmware version as ASCII text, GET DEVICE INFO (INS 1D,
 * P1 = page 0) answers a length byte and these TLVs:
 *
 *   01 USB supported capabilities (2 bytes, the CAPABILITY bits below)
 *   02 serial number (4 bytes, big-endian; absent when the MAC is unreadable)
 *   03 USB enabled capabilities (2 bytes)
 *   04 form factor (1 byte, 00 unknown)
 *   05 firmware version (3 bytes, SCARD_YK_VERSION_*)
 *   0A configuration lock (1 byte, 00 no lock code set)
 *
 * No NFC capabilities are reported. Enabled CCID capabilities are the PIV,
 * OATH and OpenPGP applets registered with the dispatcher; enabled HID
 * capabilities are those their modules announce with
 * scard_mgmt_set_usb_enabled while their USB interface is in the descriptor.
 * The serial number is the last four bytes of the factory base MAC, the
 * serial number the OpenPGP applet reports.
 *
 * WRITE CONFIG, SET MODE and DEVICE RESET are answered with 6985 and change
 * nothing; every other instruction with 6D00.
 */

#pragma once
#include <stdint.h>
#include <stdbool.h>

#include "cdc_scard/applet.h"

#ifdef __cplusplus
extern "C" {
#endif

// Firmware version every Yubico-compatible applet of the badge reports
// (management, PIV GET VERSION, OATH SELECT). yubikit gates features on it.
#define SCARD_YK_VERSION_MAJOR 5
#define SCARD_YK_VERSION_MINOR 4
#define SCARD_YK_VERSION_PATCH 3

// yubikit CAPABILITY bits.
#define SCARD_MGMT_CAP_U2F     0x0002
#define SCARD_MGMT_CAP_OPENPGP 0x0008
#define SCARD_MGMT_CAP_PIV     0x0010
#define SCARD_MGMT_CAP_OATH    0x0020
#define SCARD_MGMT_CAP_FIDO2   0x0200

// Applet descriptor for scard_register_applet().
const scard_applet_t *scard_mgmt_applet(void);

// Marks capabilities served over a USB HID interface as enabled or disabled.
// Safe to call from any task.
void scard_mgmt_set_usb_enabled(uint16_t caps, bool enabled);

#ifdef __cplusplus
}
#endif
