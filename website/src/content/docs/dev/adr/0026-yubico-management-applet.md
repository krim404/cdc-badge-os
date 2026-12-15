---
title: "ADR-0026: Read-only Yubico management applet, no YubiKey impersonation"
description: ykman reads the real applications from a read-only management applet; the badge never names itself a YubiKey.
sidebar:
  order: 26
---

**Status**: accepted
**Date**: 2026-12-14
**Source**: `components/cdc_scard/include/cdc_scard/mgmt.h`; `components/cdc_scard/src/mgmt.cpp`; `components/cdc_scard/src/scard_usb.cpp`; `components/usb_badge/usb_hid.cpp` (string descriptors)

## Context

`ykman` and yubikit read the device description and gate features on a firmware version from
the Yubico management applet. `ykman` lists only PC/SC readers named "Yubico YubiKey" unless
`--reader` names one. Renaming the USB device or reader to look like a YubiKey would make the
badge pass as a product it is not.

## Decision

- The badge registers a management applet (AID `A0 00 00 05 27 47 11 17`) while any module
  uses CCID (`scard_usb_acquire`).
  SELECT answers the version; GET DEVICE INFO answers the USB supported and enabled capabilities,
  the serial number (the OpenPGP card serial), form factor unknown, the version and no
  configuration lock. Enabled CCID capabilities are the registered PIV, OATH and OpenPGP applets;
  HID capabilities are those their modules announce while their interface is in the descriptor.
  No NFC and no Yubico OTP capability is reported.
- The applet is read-only: WRITE CONFIG, SET MODE and DEVICE RESET answer 6985 and change nothing.
- One version constant (`SCARD_YK_VERSION_*`, 5.4.3) is reported by the management, PIV and OATH
  applets and OpenPGP GET VERSION.
- The USB strings stay the badge's own ("CDC", "BadgeV1"); nothing names a YubiKey. ykman is used
  with `--reader`.

## Consequences

- Enables: `ykman --reader <name> info`, `piv` and `oath` show the badge's real applications.
- Must hold: a new Yubico-compatible applet reports `SCARD_YK_VERSION_*`, never its own number;
  the management applet stays read-only; `SCARD_MAX_APPLETS` (4) holds OpenPGP, PIV, OATH and
  the management applet, so a further card applet raises it.
- Cost: ykman needs `--reader` on every call, and feature gates follow the claimed version, not
  what the badge implements per applet.
