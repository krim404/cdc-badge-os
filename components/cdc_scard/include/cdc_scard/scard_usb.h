/*
 * Refcounted ownership of the shared USB CCID interface.
 *
 * Multiple applet modules (OpenPGP, PIV, OATH) front the single CCID
 * interface. The first acquire brings the interface up (ccid_init, the
 * management applet of cdc_scard/mgmt.h, the Security Domain of
 * cdc_scard/security_domain.h and UsbManager registration under the owner name
 * "cdc_scard"); the last release tears it
 * down. A user-facing service gate (scard_usb_set_enabled)
 * can keep the interface out of the descriptor while applet modules stay
 * registered, so re-enabling needs no module restart. Not thread-safe:
 * module start/stop runs on the main task only.
 */

#pragma once
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// Acquire a reference on the shared CCID USB interface. Returns false only
// when the CCID layer cannot start; no reference is held then and the caller
// skips its applet registration. Otherwise the reference is counted and the
// caller registers its applet. With the gate open the interface enters the
// USB descriptor unless the endpoint budget refuses it; the next acquire or
// scard_usb_set_enabled(true) tries again. With the gate closed the
// descriptor is not touched; the interface appears once the gate opens.
bool scard_usb_acquire(void);

// Drop a reference. The last release unregisters the CCID interface (when it
// is part of the descriptor). Releases without a matching successful acquire
// are ignored.
void scard_usb_release(void);

// Service gate: false keeps the CCID interface out of the USB descriptor
// regardless of the refcount. Enabling with references held registers the
// interface immediately when it is not in the descriptor yet; returns false
// when the endpoint budget refuses it.
bool scard_usb_set_enabled(bool on);
bool scard_usb_enabled(void);

// True while at least one applet module holds a reference and the interface
// is part of the USB descriptor.
bool scard_usb_in_use(void);

#ifdef __cplusplus
}
#endif
