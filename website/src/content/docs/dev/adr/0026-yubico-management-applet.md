---
title: "ADR-0026: Yubico management applet, no YubiKey impersonation"
description: ykman reads and switches the real applications through a management applet; the badge never names itself a YubiKey.
sidebar:
  order: 26
---

**Status**: accepted
**Date**: 2026-12-14
**Source**: `components/cdc_scard/include/cdc_scard/mgmt.h`; `components/cdc_scard/src/mgmt.cpp`; `components/cdc_scard/src/scard_usb.cpp`; `components/cdc_scard/src/scp.cpp`; `components/cdc_scard/src/sd.cpp`; `components/mod_hsmauth/src/HsmAuthApplet.cpp`; `components/usb_badge/usb_hid.cpp` (string descriptors)

## Context

`ykman` and yubikit read the device description and gate features on a firmware version from
the Yubico management applet. `ykman` lists only PC/SC readers named "Yubico YubiKey" unless
`--reader` names one. Renaming the USB device or reader to look like a YubiKey would make the
badge pass as a product it is not.

## Decision

- The badge registers a management applet (AID `A0 00 00 05 27 47 11 17`) while any module
  uses CCID (`scard_usb_acquire`).
  SELECT answers the version; GET DEVICE INFO answers the USB supported and enabled capabilities,
  the serial number (the OpenPGP card serial), form factor unknown, the version, the timeouts, the
  device flags and whether a lock code is set. Enabled CCID capabilities are the registered PIV,
  OATH, OpenPGP, Yubico OTP, YubiHSM Auth and FIDO applets that are not switched off;
  HID capabilities are those their modules announce while their interface is in the descriptor.
- The badge has no NFC, but device info repeats the applications of the smart card interface in the
  NFC capabilities (`0D`, `0E`). ykman takes every reader without "Yubico YubiKey" in its name for
  an NFC reader and looks the applications up there: without the tags `ykman fido` 5.9.2 ends with an error
  and ykman 6 refuses every application. The device name tag (`1B`) says "CDC Badge".
- WRITE CONFIG and SET MODE switch the applications, set the challenge-response timeout and the lock
  code. DEVICE RESET resets the announced applications and this configuration, each application
  through its own reset, and nothing else: the badge PIN, passwords, contacts, files and settings
  stay. Each command needs the unlocked badge and a confirmation on it through the touch prompt,
  two for DEVICE RESET.
- An application is announced, switched and reset by one registration
  (`scard_mgmt_register_app`) from its module's `init()`, so a stopped module is reset too.
- Switching off a CCID application hides its applet from the dispatcher (`scard_set_filter`). Its
  module keeps running and its data stays, so the management applet always stays reachable, and
  **Settings > USB > USB Services** switches the application on again, without the lock code.
  FIDO2 and U2F are one module: both together stop or start `mod_fido2`. Its applet on the smart
  card interface has a capability and a switch of its own (`1000`).
- What the badge has no use for is refused, never accepted and ignored: card eject, NFC, FIDO2 or
  U2F alone.
- Yubico OTP is an application of its own with two slots in the key store, served by `mod_2fa` over
  CCID. The badge types a slot only after a key press on it. The challenge-response entries of the
  2FA app stay separate and are never converted; for the OTP HID transport the entry designated as
  USB slot 2 comes first, and OTP slot 2 answers only without one. The capability stands for the
  applet; no keyboard interface with a Yubico USB ID exists.
- YubiHSM Auth is an application in a module of its own (`mod_hsmauth`) with 32 credentials in the
  key store. A password or management key attempt is stored before the comparison; the last wrong
  password deletes the credential, as on a YubiKey.
- The secure channel (SCP03, SCP11a, b, c) lies between the dispatcher and the applets. An applet
  gets plain commands and knows nothing of the channel, so its PIN, touch and lock rules cannot
  differ inside of it. A channel starts and ends with the applet in its state after SELECT.
- The keys of the channel belong to the Security Domain applet. It registers with the management
  applet, is no application of the device info and is not touched by DEVICE RESET.
- The factory SCP03 keys are public, as on a YubiKey, and the hosts reset the Security Domain
  without authentication, by failed handshakes. So every key change needs the unlocked badge and a
  confirmation, one per channel, and so does the reset. Failed handshakes are counted in RAM while
  the applet is selected: a lasting counter would let any host block the keys and adds nothing to
  keys of 128 bits.
- The lock code is a sealed record in the key store. Three wrong codes block it until the badge is
  locked and unlocked.
- Tag `18` (reset blocked) is not sent: it would enable `ykman config reset` in 5.9.2, but disable
  `config usb`.
- One version constant (`SCARD_YK_VERSION_*`, 5.7.4) is reported by the management, PIV, OATH,
  OTP and YubiHSM Auth applets and OpenPGP GET VERSION. 5.8.0 would open
  `ykman hsmauth credentials change-password`, which the applet already serves, and would make ykman
  5.9.2 refuse `hsmauth access change-management-key --generate`. ykman 5.9.2 and 6.0.0-beta.1 gate
  nothing else on 5.8; how other hosts take it is not known.
- The USB strings stay the badge's own ("CDC", "BadgeV1"); nothing names a YubiKey. ykman is used
  with `--reader`.

## Consequences

- Enables: `ykman --reader <name>` with `info`, `config usb`, `config set-lock-code`, `piv`, `oath`, `otp`, `openpgp`, `hsmauth`, `sd` and `fido` works on the badge's real applications.
- Must hold: a new Yubico-compatible applet reports `SCARD_YK_VERSION_*`, never its own number;
  no write without the unlocked badge and a confirmation on it; a new
  Yubico-compatible application registers with `scard_mgmt_register_app`, reset included; `SCARD_MAX_APPLETS` (8) is used up by OpenPGP, PIV, OATH, OTP, FIDO,
  YubiHSM Auth, the Security Domain and the management applet; a further card applet needs a larger table.
- Must hold: a new applet with an own command for the rest of a chained response names it in
  `ins_get_response`, and never sees or answers the classes `04` and `84`.
- Cost: `ykman info` 5.9.2 calls the badge "YubiKey 5 NFC" and lists NFC applications.
- Cost: ykman 5 needs `--reader` on every call, and feature gates follow the claimed version, not
  what the badge implements per applet.
