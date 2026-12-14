---
title: Yubico management applet
description: The read-only management applet on the CCID interface that ykman and yubikit read the device description from.
sidebar:
  order: 13
---

`ykman info` and every other `ykman` command first read the device
description from the Yubico management applet. The badge serves a read-only
copy of it on the CCID interface, next to PIV, OATH and OpenPGP. It describes
what the badge offers and never changes badge state. The code lives in
`components/cdc_scard/src/mgmt.cpp`; the applet is registered while any CCID
module runs.

```sh
ykman --reader "CDC BadgeV1" info
```

`ykman` names the device from the version and form factor it reads, so it
shows `Device type: YubiKey 5`. The badge sends no product name.

## Commands

| Command | Answer |
| --- | --- |
| `SELECT` | the AID `A0 00 00 05 27 47 11 17` or any leading part from the 5-byte RID on; answers the ASCII text `5.4.3` |
| `GET DEVICE INFO` (`1D`, P1 `00`) | a length byte and the TLVs below |
| `GET DEVICE INFO` with another page | `6A86` |
| `WRITE CONFIG` (`1C`), `SET MODE` (`16`), `DEVICE RESET` (`1F`) | `6985`, nothing changes |
| any other instruction | `6D00` |

The applet answers while the badge is locked. It holds no secret.

## Device info

| Tag | Content |
| --- | --- |
| `01` | USB supported capabilities, 2 bytes: `02 3A` (U2F, OpenPGP, PIV, OATH, FIDO2) |
| `02` | serial number, 4 bytes big-endian: the last four bytes of the factory base MAC |
| `03` | USB enabled capabilities, 2 bytes |
| `04` | form factor `00` (unknown) |
| `05` | firmware version `05 04 03` |
| `0A` | configuration lock `00` (no lock code) |

No NFC tags are sent, so `ykman` lists the applications for USB only.

A capability counts as enabled while it is reachable:

- PIV, OATH and OpenPGP while their applet is registered on the CCID
  interface, that is while their module runs;
- FIDO2 and U2F while the FIDO2 module has its HID interface in the USB
  descriptor.

The [OTP HID challenge-response](/dev/proto/otp-hid-cr/) module is not
Yubico OTP and is not announced.

`ykman` reaches only the CCID applications over `--reader`. FIDO2 needs its own
tools.

The serial number equals the OpenPGP card serial (`gpg --card-status`) and the
last eight hex digits of the USB serial string; `ykman` prints it in decimal.
The MAC is no secret: the USB descriptor carries it as the serial string.
The PIV `GET SERIAL` answer is a separate random number (see
[PIV smart card](/dev/proto/piv/#identity)).

## Version

The badge reports 5.4.3 everywhere a Yubico host reads a version: the
management applet, PIV `GET VERSION`, the OATH `SELECT` and the OpenPGP
`GET VERSION` (`F1`, BCD). The value is
`SCARD_YK_VERSION_*` in `components/cdc_scard/include/cdc_scard/mgmt.h`.
`ykman` gates features on it, for example the 3DES default PIV management
key.
