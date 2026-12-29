/*
 * Yubico management applet (AID A0 00 00 05 27 47 11 17).
 *
 * yubikit and ykman read the device description from this applet and change
 * the USB configuration through it. SELECT answers the firmware version as
 * ASCII text. GET DEVICE INFO (INS 1D, P1 = page) answers a length byte and
 * these TLVs, split into pages of at most 255 bytes:
 *
 *   01 USB supported capabilities (2 bytes, the CAPABILITY bits below)
 *   02 serial number (4 bytes, big-endian; absent when the MAC is unreadable)
 *   03 USB enabled capabilities (2 bytes)
 *   04 form factor (1 byte, 00 unknown)
 *   05 firmware version (3 bytes, SCARD_YK_VERSION_*)
 *   06 auto-eject timeout (2 bytes, always 0)
 *   07 challenge-response timeout (1 byte, seconds)
 *   08 device flags (1 byte, always 0)
 *   0A configuration lock (1 byte, 01 while a lock code is set)
 *   0D, 0E NFC supported and enabled capabilities (2 bytes each): what the smart
 *      card interface serves, see below; the badge has no NFC
 *   10 pages that follow this one (1 byte, absent on the last page)
 *   1B device name ("CDC Badge")
 *
 * The applications are those registered with scard_mgmt_register_app: device
 * info, WRITE CONFIG, SET MODE, DEVICE RESET and the badge menu all go by that
 * registration. ykman takes a reader without "Yubico YubiKey" in its name for an
 * NFC reader and looks up the applications in the NFC capabilities, so these
 * repeat the ones the smart card interface serves. A CCID application is
 * enabled while its applet is registered and not switched off here; the HID
 * capabilities are those their modules announce with
 * scard_mgmt_set_usb_enabled while their USB interface is in the descriptor.
 * The serial number is the last four bytes of the factory base MAC, the
 * serial number the OpenPGP applet reports.
 *
 * WRITE CONFIG (1C) and SET MODE (16) change the enabled applications, the
 * challenge-response timeout and the lock code. A switched-off CCID
 * application answers no SELECT; its module keeps running on the badge and
 * its data stays. The capabilities of one application (FIDO2 and U2F) can only
 * be switched together. FIDO over the smart card (1000) is an application of
 * its own that needs them: a request without FIDO2 and U2F leaves its switch as
 * it is. All three commands are refused with 6985 while the
 * applets are locked, without a host (scard_mgmt_init), when the user declines
 * and for settings the badge has no use for (NFC, card eject).
 *
 * DEVICE RESET (1F) resets every registered application, also one whose module
 * is stopped, and then the configuration above, which switches every
 * application on. Nothing else on the badge changes. When an application is not
 * completely reset the others still are, the configuration stays, the answer is
 * 6581 and a repeated DEVICE RESET finishes the work. A lock code refuses it
 * with 6982: the command cannot carry one.
 *
 * The lock code sits in the key store. Three wrong codes block it (6983)
 * until the badge is locked and unlocked or restarted.
 */

#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "cdc_scard/applet.h"

#ifdef __cplusplus
extern "C" {
#endif

// Firmware version every Yubico-compatible applet of the badge reports
// (management, PIV GET VERSION, OATH and YubiHSM Auth SELECT). yubikit gates features on it.
#define SCARD_YK_VERSION_MAJOR 5
#define SCARD_YK_VERSION_MINOR 7
#define SCARD_YK_VERSION_PATCH 4

// yubikit CAPABILITY bits.
#define SCARD_MGMT_CAP_OTP     0x0001
#define SCARD_MGMT_CAP_U2F     0x0002
#define SCARD_MGMT_CAP_OPENPGP 0x0008
#define SCARD_MGMT_CAP_PIV     0x0010
#define SCARD_MGMT_CAP_OATH    0x0020
#define SCARD_MGMT_CAP_HSMAUTH 0x0100
#define SCARD_MGMT_CAP_FIDO2   0x0200
#define SCARD_MGMT_CAP_FIDO_CCID 0x1000  // FIDO2 and U2F over the smart card interface

typedef enum {
    SCARD_MGMT_LOCK_UNCHANGED,
    SCARD_MGMT_LOCK_SET,
    SCARD_MGMT_LOCK_CLEAR,
} scard_mgmt_lock_t;

// An application of the badge that hosts see.
typedef struct {
    const char *applet;  // dispatcher name of its CCID applet, NULL when it has none
    const char *label;   // name for the user, not translated
    const char *module;  // module that serves it
    uint16_t caps;       // its CAPABILITY bits, switched together
    // Erases all data of the application, as its own reset command does, and
    // returns true only when nothing is left. Runs on the CCID worker under
    // the dispatcher lock, also while the module is stopped. NULL when the
    // reset of another application of the module covers it.
    bool (*reset)(void);
} scard_mgmt_app_t;

#define SCARD_MGMT_MAX_APPS 8

// Registers an application; `app` must stay valid. Call from the module's
// init(), which runs for stopped modules too, before USB starts. Registering
// the same descriptor again changes nothing.
bool scard_mgmt_register_app(const scard_mgmt_app_t *app);

// The registered application at `index`, or NULL past the last one.
const scard_mgmt_app_t *scard_mgmt_app_at(size_t index);

// What a host asks to change, for the user to confirm.
typedef struct {
    uint16_t caps_on;     // capabilities to switch on
    uint16_t caps_off;    // capabilities to switch off
    scard_mgmt_lock_t lock;
    bool device_reset;    // reset of every application; the other fields are zero
} scard_mgmt_change_t;

// The part of the badge that talks to the user and to the modules. Every
// function runs on the CCID worker under the dispatcher lock.
typedef struct {
    // Asks the user on the badge and waits for the answer.
    bool (*confirm)(const scard_mgmt_change_t *change);
    // Starts what the applet cannot switch itself once the response is sent:
    // applications without an applet, modules that do not run, a USB
    // re-enumeration.
    void (*apply)(uint16_t caps_on, uint16_t caps_off, bool reenumerate);
} scard_mgmt_host_t;

// Loads the stored configuration and applies it to the dispatcher. Call once
// at boot, before the first applet and application are registered.
void scard_mgmt_init(const scard_mgmt_host_t *host);

// Whether a CCID application is switched on, and the switch for the badge's
// own menu; false when the change is not stored. Any task but an applet
// callback; the setter waits for an APDU in progress.
bool scard_mgmt_app_enabled(uint16_t cap);
bool scard_mgmt_set_app_enabled(uint16_t cap, bool enabled);

// The serial number of tag 02, big-endian; false when the MAC is unreadable.
bool scard_mgmt_serial(uint8_t out[4]);

// Stored challenge-response timeout in seconds, 0 for the default of the
// application that asks. For applet callbacks: runs under the dispatcher lock.
uint8_t scard_mgmt_chalresp_timeout(void);

// Applet descriptor for scard_register_applet().
const scard_applet_t *scard_mgmt_applet(void);

// Marks capabilities served over a USB HID interface as enabled or disabled.
// Safe to call from any task.
void scard_mgmt_set_usb_enabled(uint16_t caps, bool enabled);

#ifdef __cplusplus
}
#endif
