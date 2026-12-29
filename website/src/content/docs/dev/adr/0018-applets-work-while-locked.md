---
title: "ADR-0018: Applets with their own credential work on the locked badge"
description: The badge lock refuses only commands no applet credential authorizes, with 6985 and a toast.
sidebar:
  order: 18
---

**Status**: accepted
**Date**: 2026-12-14
**Source**: `components/cdc_core/include/cdc_core/usb_applet_lock.h`; `components/cdc_scard/include/cdc_scard/applet.h`; `components/cdc_scard/src/scard.cpp`; `components/cdc_core/src/UsbKeepUnlocked.cpp`

## Context

USB applets (OpenPGP, PIV, OATH, Yubico OTP, YubiHSM Auth, FIDO2, OTP-HID challenge-response) are used from a host while
the badge often sits locked. Requiring the badge PIN on the keypad on top of the applet's own PIN
stalls host tools with endless PIN prompts. Commands that no applet credential protects must
still not run on a locked badge.

## Decision

- `usb_applets_locked()` is the single decision point: locked while the badge is locked and the
  USB keep-unlocked mode is not active.
- An applet guarded by its own PIN, management key or access key works while locked; its PIN
  checks, retry counters and lockout apply unchanged. FIDO2 works on the locked badge: the
  keypress on the badge is its user presence gate and the ClientPIN its user verification.
- A public factory credential (OpenPGP default PINs, PIV and YubiHSM Auth default management
  key, factory PIN and PUK of an own PIV PIN) authorizes nothing on the locked badge, and neither does a PIV key whose
  PIN and touch policy are both "never".
- An applet declares the commands no credential authorizes (`refused_while_locked`). While
  locked the dispatcher answers them with 6985 without calling the applet and reports the
  refusal (ADR-0017). Reads of public card data stay available.
- A command inside a secure channel is decrypted first and then takes the same path, so the rule sees
  the plain command.
- The first APDU that sees the lock resets the card, so a PIN verified before the lock must be
  verified again.

## Consequences

- Enables: gpg, ykman and browsers keep working against a locked badge with the applet's own PIN.
- Must hold: every new applet command either needs an applet credential or is listed in
  `refused_while_locked`; the lock rule stays in `usb_applets_locked()` only.
- Cost: the security of applet operations on a locked badge rests on the applet PIN and on a
  host that does not cache it.
