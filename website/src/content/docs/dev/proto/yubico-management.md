---
title: Yubico management applet
description: The management applet on the CCID interface through which ykman and yubikit read the device description and switch USB applications.
sidebar:
  order: 13
---

`ykman info` and every other `ykman` command first read the device
description from the Yubico management applet. The badge serves its own on the
CCID interface, next to PIV, OATH, OpenPGP, Yubico OTP, YubiHSM Auth and FIDO. `ykman config` changes the USB
applications through it. The code lives in
`components/cdc_scard/src/mgmt.cpp`, its badge side (prompt, module switches)
in `components/cdc_os_ui/src/CardConfigUi.cpp`; the applet is registered while
any CCID module runs.

```sh
ykman --reader "CDC BadgeV1" info
ykman --reader "CDC BadgeV1" config usb --disable PIV
ykman --reader "CDC BadgeV1" config set-lock-code --generate
```

`ykman` 5.9.2 names the device from the version, form factor and NFC tags it
reads, so it shows `Device type: YubiKey 5 NFC`. The badge has no NFC, see
[Device info](#device-info). `ykman` 6 shows the name the badge sends, `CDC Badge`.
The user guide is [Using ykman](/guide/ykman/).

## Commands

| Command | Answer |
| --- | --- |
| `SELECT` | the AID `A0 00 00 05 27 47 11 17` or any leading part from the 5-byte RID on; answers the ASCII text `5.7.4` |
| `GET DEVICE INFO` (`1D`, P1 page) | a length byte and the TLVs below, at most 255 bytes per page; `6A86` for a page that does not exist |
| `WRITE CONFIG` (`1C`) | changes the configuration, see below |
| `SET MODE` (`16`, P1 `11`) | mode code, challenge-response timeout, eject timeout (2 bytes): switches the applications of the USB interfaces the mode names, otherwise like `WRITE CONFIG` |
| `DEVICE RESET` (`1F`, no data) | resets the applications, see [below](#resetting-the-applications) |
| any other instruction | `6D00` |

The applet answers reads while the badge is locked. The three writing commands
need the unlocked badge, also in the USB keep-unlocked mode, and a
confirmation on the badge within 15 seconds; otherwise they answer `6985` and
change nothing.

## Changing the configuration

The data of `WRITE CONFIG` is a length byte and these TLVs:

| Tag | Content |
| --- | --- |
| `03` | USB enabled capabilities, 2 bytes |
| `07` | challenge-response timeout in seconds, 1 byte: the time the touch prompt of an [OTP slot](/dev/proto/yubico-otp/#confirmation-and-lock) waits; 0 for 15 seconds |
| `0A` | new lock code, 16 bytes; 16 zero bytes remove it |
| `0B` | current lock code, 16 bytes |
| `0C` | empty: re-enumerate USB after the change |
| `06`, `08` | auto-eject timeout and device flags: only zero is accepted, the badge has no card eject |
| `0E`, `17` | NFC settings: refused |

- **PIV, OATH, OpenPGP, Yubico OTP, YubiHSM Auth**: a switched-off application answers `SELECT` with
  `6A82`. Its module keeps running on the badge and nothing is deleted.
  Switching on an application whose module is off starts the module.
- **FIDO2 and U2F** are one module: both together stop or start it, and USB
  re-enumerates half a second after the answer. One of the two alone is
  refused.
- **FIDO over the smart card** (`10 00`) hides or shows the
  [FIDO applet](/dev/proto/fido2-ctap/#transport-smart-card) like the other CCID
  applications; FIDO over HID keeps running. It needs FIDO2 and U2F: a request
  that switches them off leaves this switch as it is. `ykman` 5.9.2 does not know
  the bit and drops it whenever it switches another application off, so
  `WRITE CONFIG` switches it off only when it is the one application to go.
- A request that changes nothing is answered `9000` without a prompt.
- `SET MODE` with the interface OTP means the Yubico OTP application; its interface
  CCID leaves OTP out.
- **Settings > USB > USB Services** and `USBSVC ENABLE piv`, `oath`,
  `openpgp`, `otp`, `hsmauth` or `fido` switch the applications on the badge, without the lock code.

| Status | Meaning |
| --- | --- |
| `9000` | stored |
| `6581`, `6A84` | not stored: storage error, storage full |
| `63C0` | wrong lock code |
| `6982` | a lock code is set and the command carries none |
| `6983` | lock code blocked after three wrong ones, until the badge is locked and unlocked or restarted |
| `6985` | badge locked, declined on the badge, or a setting the badge does not have |
| `6A80` | malformed data, unknown tag or a capability the badge does not support |

The lock code protects the configuration against hosts. It is stored sealed in
the [key store](/dev/build-system/#flash-and-partition-layout), so it needs a
badge PIN. A forgotten lock code goes only with a full wipe.

## Resetting the applications

`DEVICE RESET` erases, after two confirmations on the badge, the data of every
application the applet announces, also of one that is switched off or whose
module is stopped:

- PIV: all keys, certificates and data objects except the attestation key and its
  certificate; the management key and an own PIN and PUK go back to their factory values
- OATH: all TOTP and HOTP accounts and the access key; challenge-response
  entries stay
- Yubico OTP: both slots, without asking for their access codes
- YubiHSM Auth: all credentials; the management key goes back to its factory value
- OpenPGP: all keys except the attestation key with its certificate, the
  cardholder data and certificates; PW1 and PW3 go back to their defaults
- FIDO2 and U2F: all credentials, the large blobs and the FIDO2 settings,
  including the minimum PIN length

Then the configuration of this applet goes back to its default: every
application on (stopped modules start), no challenge-response timeout. The
badge PIN, passwords, contacts, received GPG keys, files, plugins, settings and the
keys of the [Security Domain](/dev/proto/secure-channel/#security-domain) stay.

`9000` means that everything is reset. If one application fails, the others are
reset all the same, the configuration stays and the answer is `6581`; repeat
the command to finish. While a lock code is set the answer is `6982`: neither
`ykman` version sends a code with this command, so remove it first with
`ykman config set-lock-code --clear`.

`ykman` 5.9.2 refuses `config reset` on its own (it expects tag `18`, which
would block `config usb`).

## Device info

| Tag | Content |
| --- | --- |
| `01` | USB supported capabilities, 2 bytes: `13 3B` (Yubico OTP, U2F, OpenPGP, PIV, OATH, YubiHSM Auth, FIDO2, FIDO over the smart card) |
| `02` | serial number, 4 bytes big-endian: the last four bytes of the factory base MAC |
| `03` | USB enabled capabilities, 2 bytes |
| `04` | form factor `00` (unknown) |
| `05` | firmware version `05 07 04` |
| `06` | auto-eject timeout `00 00` |
| `07` | challenge-response timeout in seconds |
| `08` | device flags `00` |
| `0A` | configuration lock: `01` while a lock code is set |
| `0D`, `0E` | NFC supported and enabled capabilities, 2 bytes each: the applications the smart card interface serves |
| `1B` | device name `CDC Badge` |
| `10` | number of pages that follow, on every page but the last; one page holds all of today's tags |

The badge has no NFC. `ykman` takes a reader without "Yubico YubiKey" in its
name for an NFC reader and looks up the applications in the NFC tags, so these
repeat what the smart card interface serves. FIDO2 and U2F appear there while the
FIDO applet is registered.

A capability counts as enabled while it is reachable:

- PIV, OATH, OpenPGP, Yubico OTP, YubiHSM Auth and FIDO over the smart card while their applet is registered on the CCID
  interface, that is while their module runs, and not switched off;
- FIDO2 and U2F while the FIDO2 module has its HID interface in the USB
  descriptor.

Yubico OTP stands for the [OTP applet](/dev/proto/yubico-otp/); the
[OTP HID challenge-response](/dev/proto/otp-hid-cr/) module is not announced.

`ykman` reaches only the CCID applications, FIDO included, through the reader.

The serial number equals the OpenPGP card serial (`gpg --card-status`) and the
last eight hex digits of the USB serial string; `ykman` prints it in decimal.
The MAC is no secret: the USB descriptor carries it as the serial string.
The PIV `GET SERIAL` answer is a separate random number (see
[PIV smart card](/dev/proto/piv/#identity)).

## Version

The badge reports 5.7.4 everywhere a Yubico host reads a version: the
management applet, PIV `GET VERSION`, the OATH, OTP and YubiHSM Auth `SELECT` and the OpenPGP
`GET VERSION` (`F1`, BCD). The value is
`SCARD_YK_VERSION_*` in `components/cdc_scard/include/cdc_scard/mgmt.h`.
`ykman` gates features on it, for example the default PIV management
key.
